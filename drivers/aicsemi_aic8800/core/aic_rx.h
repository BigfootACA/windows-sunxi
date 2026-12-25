/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800 FullMAC receive path: bus buffer to MSDUs.
 *
 * Framing and descriptor layouts follow the vendor driver
 * (radxa-pkg/aic8800: aicwf_txrxif.c, rwnx_rx.c, rwnx_rx.h; Copyright (C)
 * RivieraWaves, AICSemi). The vendor driver checks neither packet numbers nor
 * A-MSDU subframe addresses nor fragment keys; the rules for those come from
 * IEEE 802.11 and the "FragAttacks" recommendations.
 *
 * The firmware decrypts and leaves the 802.11 header and the security header
 * in front of the data. Reordering, reassembly and A-MSDU splitting are the
 * host's work.
 *
 * No allocation, no locks, no clock and no global state: the caller hands in
 * the memory and the time in milliseconds (any epoch, may wrap) and
 * serialises all calls on one aic_rx. Callbacks run inside these calls and
 * must not call back into the same aic_rx.
 */
#pragma once
#include "aic_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Splitting a bus buffer into frames ---- */

typedef enum {
    AIC_SPLIT_USB_DATA,    /* data endpoint, several frames, data unaligned */
    AIC_SPLIT_USB_MESSAGE, /* message endpoint, frames aligned to 4 */
    AIC_SPLIT_SDIO,        /* the same alignment */
    /* One frame per buffer: PCIe, USB of AIC8801/DC/DW, D80X2 SuperSpeed. */
    AIC_SPLIT_SINGLE
} aic_split_mode;

enum {
    AIC_RX_DESCRIPTOR = 60, /* in front of every data frame */
    AIC_FRAME_DATA = 0      /* aic_split_frame.type of a data frame */
};

typedef struct {
    const uint8_t *data;
    size_t length;
    size_t offset;
    aic_split_mode mode;
} aic_split;

typedef struct {
    uint8_t type; /* AIC_FRAME_DATA, or 0x11 response, 0x12 confirmation, .. */
    /* Data: descriptor and 802.11 frame. Otherwise the body behind the
     * 4-byte header. */
    const uint8_t *data;
    size_t length;
} aic_split_frame;

void aic_split_init(aic_split *split, aic_split_mode mode, const uint8_t *data,
                    size_t length);
/* 1: a frame, 0: end of the buffer, -1: malformed, the rest is unusable. */
int aic_split_next(aic_split *split, aic_split_frame *frame);

/* ---- Receive descriptor ---- */

typedef enum {
    AIC_CIPHER_NONE = 0,
    AIC_CIPHER_WEP = 1,
    AIC_CIPHER_TKIP = 2,
    AIC_CIPHER_CCMP128 = 3,
    AIC_CIPHER_CCMP256 = 4,
    AIC_CIPHER_GCMP128 = 5,
    AIC_CIPHER_GCMP256 = 6,
    AIC_CIPHER_WAPI = 7
} aic_cipher; /* as the firmware reports them */

typedef struct {
    uint32_t length;    /* of the 802.11 frame */
    uint32_t status;    /* raw status word */
    uint8_t cipher;     /* aic_cipher the hardware removed */
    uint8_t error;      /* FIFO overflow, PHY, FCS or undefined error */
    uint8_t amsdu;
    uint8_t management; /* handed up whole, for the host's own state machine */
    uint8_t four_address;
    uint8_t reorder;    /* part of a block-ack agreement */
    uint8_t upload;
    uint8_t monitor;
    uint8_t vif;         /* 0xff: unknown */
    uint8_t station;     /* 0xff: unknown */
    uint8_t destination; /* access point: receiving station, 0xff: none */
    uint8_t band;
    uint16_t frequency;  /* MHz */
    int8_t rssi;         /* dBm */
} aic_rx_info;
/* 1, or 0 when data is too short for descriptor and frame. */
int aic_rx_get_info(const uint8_t *data, size_t length, aic_rx_info *info);

/* ---- Receive engine ---- */

enum {
    AIC_RX_WINDOW = 64,       /* largest block-ack window */
    AIC_RX_TIDS = 8,
    AIC_RX_COUNTERS_PN = 9,   /* one replay counter per TID, one for mgmt */
    AIC_RX_FRAGMENTS = 4,     /* MSDUs in reassembly per peer */
    AIC_RX_REORDER_MS = 50,
    AIC_RX_FRAGMENT_MS = 500,
    AIC_RX_REKEY_MS = 1000,
    AIC_RX_IDLE = 0x7fffffff  /* aic_rx_poll(): no timer needed */
};

/* Reasons and events, each with a counter. */
typedef enum {
    AIC_RX_OK = 0,      /* accepted: delivered or waiting in the engine */
    AIC_RX_MSDUS,       /* MSDUs delivered */
    AIC_RX_MALFORMED,
    AIC_RX_ERROR,       /* error bit in the descriptor */
    AIC_RX_NOT_FOR_HOST, /* monitor frame or no upload flag */
    AIC_RX_UNKNOWN_PEER,
    AIC_RX_WRONG_ADDRESS,
    AIC_RX_ECHO,        /* our own group frame, repeated by the AP */
    AIC_RX_FOUR_ADDRESS,
    AIC_RX_NO_DATA,     /* null frames */
    AIC_RX_UNDECRYPTED, /* protected, but the hardware had no key */
    AIC_RX_PLAINTEXT,   /* unprotected although a key is installed */
    AIC_RX_NO_KEY,      /* decrypted with a key the engine does not know */
    AIC_RX_CIPHER,      /* wrong or unsupported cipher */
    AIC_RX_REPLAY,
    AIC_RX_DUPLICATE,
    AIC_RX_OLD,         /* behind the reorder window */
    AIC_RX_GAPS,        /* sequence numbers given up */
    AIC_RX_TIMEOUTS,
    AIC_RX_NO_BUFFER,   /* window moved early, or fragment dropped */
    AIC_RX_RESYNC,      /* peer restarted its sequence numbers */
    AIC_RX_FRAGMENT,    /* fragment that does not fit the others */
    AIC_RX_FRAGMENT_TIMEOUT,
    AIC_RX_AMSDU,       /* malformed A-MSDU */
    AIC_RX_AMSDU_SPOOF, /* subframe destination is an LLC/SNAP header */
    AIC_RX_AMSDU_ADDRESS, /* subframe for someone else */
    AIC_RX_PORT_CLOSED,
    AIC_RX_EAPOL_ADDRESS, /* EAPOL not sent to us */
    AIC_RX_MANAGEMENT,  /* management frames delivered */
    AIC_RX_REASONS
} aic_rx_reason;

/*
 * One MSDU for the network stack.
 *
 * header is a complete 24-byte 802.11 data header without QoS and HT control
 * fields and with the Protected, Retry, fragment and A-MSDU bits clear; from
 * an access point it has From DS set (A1 = DA, A2 = BSSID, A3 = SA), from a
 * station To DS (A1 = BSSID, A2 = SA, A3 = DA). payload starts with the
 * LLC/SNAP header as received. WiFiCx takes native 802.11 frames; giving it
 * the plainest header avoids that it reorders, decrypts or splits again. Two
 * parts, because subframes of an A-MSDU have no room for a header in place:
 * copy header, then payload, into one receive buffer.
 */
enum { AIC_RX_HEADER = 24 };
typedef struct {
    uint8_t header[AIC_RX_HEADER];
    const uint8_t *payload; /* valid during the callback only */
    size_t payload_length;
    uint16_t ethertype;     /* 0: no SNAP header */
    uint8_t tid;            /* 0 without a QoS field */
    uint8_t station;
    uint8_t vif;
    uint8_t cipher;         /* AIC_CIPHER_NONE: arrived in the clear */
    int8_t rssi;
} aic_rx_msdu;

/* A management frame without its security header. */
typedef struct {
    const uint8_t *header; /* 24 bytes; the Protected bit may be set */
    const uint8_t *body;
    size_t body_length;
    uint16_t frequency;
    uint8_t vif;           /* 0xff: unknown */
    uint8_t station;       /* 0xff: unknown */
    uint8_t cipher;        /* AIC_CIPHER_NONE: not protected (check for PMF) */
    int8_t rssi;
} aic_rx_mgmt;

typedef struct {
    uint32_t length;
    uint32_t time;
    uint8_t used;
    uint8_t cipher;
    int8_t rssi;
} aic_rx_slot;

typedef struct {
    uint64_t pn[AIC_RX_COUNTERS_PN];
    uint64_t old_pn[AIC_RX_COUNTERS_PN]; /* of the key this one replaced */
    uint32_t installed;                  /* time */
    uint8_t cipher; /* AIC_CIPHER_NONE: no key */
    uint8_t rekey;
} aic_rx_key;

typedef struct {
    uint16_t slot[AIC_RX_WINDOW]; /* index + 1 by sequence % window */
    uint32_t given_up_at[AIC_RX_WINDOW]; /* time, by sequence % window */
    uint64_t given_up; /* one bit for each of them: skipped, not seen since */
    uint16_t head;                /* next sequence number to deliver */
    uint16_t window;
    uint16_t stored;
    uint16_t old_run;             /* consecutive frames far behind head */
    uint16_t last;                /* last sequence control, for duplicates */
    uint8_t last_valid;
    uint8_t active;
    uint8_t manual;               /* aic_rx_ba_add(), not the frame flag */
} aic_rx_tid;

typedef struct {
    uint64_t pn;
    uint32_t time;
    uint32_t length;
    uint16_t slot; /* index + 1; 0: free */
    uint16_t sequence;
    uint8_t tid;
    uint8_t next;
    uint8_t cipher;
    uint8_t key;
} aic_rx_fragment;

typedef struct {
    uint8_t used;
    uint8_t access_point; /* we are the access point */
    uint8_t station, vif;
    uint8_t port_open;
    uint8_t local[6], remote[6];
    aic_rx_key pairwise[4], group[4];
    aic_rx_tid tid[AIC_RX_TIDS];
    aic_rx_tid plain; /* duplicate detection of non-QoS frames */
    aic_rx_fragment fragment[AIC_RX_FRAGMENTS];
} aic_rx_peer;

/* Why sequence numbers were given up. */
typedef enum {
    AIC_RX_BY_TIMEOUT, /* a later frame waited for AIC_RX_REORDER_MS */
    AIC_RX_BY_WINDOW,  /* a frame came from beyond the window */
    AIC_RX_BY_BUFFER,  /* no memory for another waiting frame */
    AIC_RX_BY_REQUEST, /* aic_rx_bar() */
    AIC_RX_BY_FLUSH,   /* end or restart of the agreement, a new key */
    AIC_RX_CAUSES
} aic_rx_cause;

/* Times in ms: below 2, 10, 20, 50 and 200, and the rest. */
enum { AIC_RX_TIMES = 6 };

/*
 * What putting frames in order costs. The caller may clear it, for values of
 * an interval. The times are as exact as the clock of the caller.
 */
typedef struct {
    uint32_t skipped[AIC_RX_CAUSES]; /* what count[AIC_RX_GAPS] counts */
    /* Skipped frames that came after all, by the time since the skip; only
     * those that count[AIC_RX_OLD] has as well. */
    uint32_t late[AIC_RX_TIMES], late_most;
    /* Frames that waited for an earlier one, by the time they waited. */
    uint32_t waited[AIC_RX_TIMES], waited_most;
} aic_rx_order;

typedef void (*aic_rx_msdu_fn)(void *context, const aic_rx_msdu *msdu);
typedef void (*aic_rx_mgmt_fn)(void *context, const aic_rx_mgmt *frame);

/*
 * Memory of the caller; it must stay valid. slots describe the
 * slot_count * slot_size bytes at buffers. Only frames that arrive early and
 * fragments are copied there, the others are delivered from the bus buffer.
 */
typedef struct {
    aic_rx_peer *peers;
    size_t peer_count;
    aic_rx_slot *slots;
    size_t slot_count; /* at most 65535; 64 or more for a full window */
    uint8_t *buffers;
    size_t slot_size;  /* one 802.11 frame with its headers */
    aic_rx_msdu_fn msdu;
    aic_rx_mgmt_fn mgmt; /* may be NULL */
    void *context;
} aic_rx_config;

typedef struct {
    aic_rx_config config;
    uint32_t count[AIC_RX_REASONS];
    aic_rx_order order;
} aic_rx;

int aic_rx_init(aic_rx *rx, const aic_rx_config *config);

/* local: our address on that interface; remote: the peer (AP or station). A
 * known station index is replaced. Without keys, port closed. */
int aic_rx_peer_add(aic_rx *rx, uint8_t station, uint8_t vif,
                    int access_point, const uint8_t local[6],
                    const uint8_t remote[6]);
void aic_rx_peer_remove(aic_rx *rx, uint8_t station);
int aic_rx_set_port(aic_rx *rx, uint8_t station, int open);
/*
 * Tells the engine about a key; rx_pn is the last packet number used (0 for a
 * pairwise key, the RSC of the handshake for a group key). First key: call
 * before the firmware gets it. Replacing a key: call when the firmware
 * confirmed it; frames of the old key that are still on the way are checked
 * against the old counters for AIC_RX_REKEY_MS. Never call it twice for the
 * same key material, that would allow replays.
 */
int aic_rx_set_key(aic_rx *rx, uint8_t station, int pairwise, uint8_t key_id,
                   aic_cipher cipher, uint64_t rx_pn, uint32_t now);
int aic_rx_clear_key(aic_rx *rx, uint8_t station, int pairwise,
                     uint8_t key_id);

/*
 * Block-ack agreements. The firmware negotiates them itself and only marks
 * the frames, so the engine starts a window with the first marked frame.
 * These calls are for firmware that reports the agreement.
 */
int aic_rx_ba_add(aic_rx *rx, uint8_t station, uint8_t tid, uint16_t start,
                  uint16_t window, uint32_t now);
int aic_rx_ba_delete(aic_rx *rx, uint8_t station, uint8_t tid, uint32_t now);
/* Block-ack request: everything before start is given up. */
int aic_rx_bar(aic_rx *rx, uint8_t station, uint8_t tid, uint16_t start,
               uint32_t now);
/* Delivers everything that waits, in order. */
int aic_rx_flush(aic_rx *rx, uint8_t station, uint32_t now);

/*
 * One data frame from aic_split_next(). AIC_RX_UNKNOWN_PEER: the frame may
 * have overtaken the connect indication on the other endpoint; the caller may
 * keep it and try again after aic_rx_peer_add().
 */
aic_rx_reason aic_rx_frame(aic_rx *rx, const uint8_t *data, size_t length,
                           uint32_t now);
/* Handles expired reorder gaps and fragments. Returns the milliseconds until
 * the next call is needed, AIC_RX_IDLE when nothing waits. Call it after each
 * bus buffer and from the timer. */
uint32_t aic_rx_poll(aic_rx *rx, uint32_t now);

#ifdef __cplusplus
}
#endif
