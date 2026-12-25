/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800 FullMAC transmit path: 802.11 frame to bus frame, transmit
 * confirmations and flow-control accounting.
 *
 * Descriptor layouts and framing rules follow the vendor driver
 * (radxa-pkg/aic8800: ipc_shared.h, rwnx_tx.c, aicwf_usb.c, aicwf_sdio.c,
 * pcie_host.c; Copyright (C) RivieraWaves, AICSemi). No allocation, no locks
 * and no global state: the caller serialises the calls of one direction.
 *
 * The firmware builds the over-the-air header, the LLC/SNAP header and the
 * security header itself. It gets a descriptor with the addresses, the TID
 * and the EtherType, followed by the MSDU without its LLC/SNAP header.
 */
#pragma once
#include "aic_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AIC_TX_USB = 0,      /* all USB chips */
    AIC_TX_SDIO_OLD = 1, /* AIC8801, AIC8800DC, AIC8800DW */
    AIC_TX_SDIO = 2,     /* AIC8800D80 and later */
    AIC_TX_PCIE = 3,     /* AIC8800D80 */
    AIC_TX_PCIE_X2 = 4,  /* AIC8800D80X2 */
    AIC_TX_LAYOUTS
} aic_tx_bus;

enum {
    AIC_TX_BUS_HEADER = 4,
    /*
     * One firmware buffer is 1536 bytes on SDIO and holds bus header,
     * descriptor and payload. The same limit is used on every bus.
     */
    AIC_TX_PAYLOAD_MAX = 1504,
    AIC_TX_PREFIX_MAX = 52, /* largest descriptor of all layouts */
    /* A buffer of this size holds every USB or SDIO frame. */
    AIC_TX_FRAME_MAX = 1536
};

enum { AIC_STA_NONE = 0xff, AIC_TID_NONE = 0xff };
enum { AIC_VIF_MAX = 4, AIC_REMOTE_STA = 32, AIC_REMOTE_STA_OLD = 8 };
enum { AIC_ETHERTYPE_EAPOL = 0x888e, AIC_ETHERTYPE_WAPI = 0x88b4 };

/* Firmware transmit queues (descriptor field "ac"). */
enum {
    AIC_AC_BK = 0,
    AIC_AC_BE = 1,
    AIC_AC_VI = 2,
    AIC_AC_VO = 3,
    AIC_AC_GROUP = 4 /* access point: sent after the DTIM beacon */
};

/* Descriptor flags. */
enum {
    AIC_TXD_MORE_DATA = 1 << 2,
    AIC_TXD_MGMT = 1 << 3,
    AIC_TXD_MGMT_NO_CCK = 1 << 4,
    /* The firmware signs a management frame to a group. For one to a station,
     * see aic_tx_shield. */
    AIC_TXD_MGMT_ROBUST = 1 << 7,
    AIC_TXD_EOSP = 1 << 9,
    /* For aic_tx_prepare_mgmt only: the frame comes from aic_tx_shield. */
    AIC_TX_SHIELDED = 1 << 15
};

/*
 * Where the fields are. "none" marks a field the layout does not have.
 * Offsets count from the start of the descriptor.
 */
enum { AIC_TXD_NONE = 0xff };
typedef struct {
    uint8_t bus_header;    /* 4, or 0: descriptor and payload go by DMA */
    uint8_t length_header; /* header length field includes the header */
    uint8_t length_padded; /* header length field includes the padding */
    uint8_t checksum;      /* header byte 3 is a CRC-8 of bytes 0..2 */
    uint8_t pad_always;    /* pad every frame to 4, not only confirmed ones */
    uint8_t confirm_deauth;
    uint8_t size;          /* descriptor bytes written in front of the data */
    uint8_t packet_length;
    uint8_t host_id;
    uint8_t destination;
    uint8_t source;
    uint8_t ethertype;
    uint8_t packet_count;
    uint8_t ac;
    uint8_t tid;
    uint8_t vif;
    uint8_t station;
    uint8_t flags;
    uint8_t queue;       /* PCIe: second copy of "ac", 32 bits */
    uint8_t dma_address; /* PCIe: bus address of the payload, 32 bits */
    uint8_t ready;       /* PCIe: see aic_tx_layout_get() */
    uint8_t pattern;     /* PCIe: 0xac123456 */
} aic_tx_layout;

/*
 * NULL for an unknown bus.
 *
 * USB: one frame per bulk transfer. A frame whose length is a multiple of the
 * endpoint's packet size needs a zero-length packet (aic_tx_needs_zlp).
 *
 * SDIO: frames may be concatenated into one transfer; aic_sdio_tail() closes
 * it. Every frame costs one firmware buffer (aic_sdio_credits).
 *
 * PCIe: no bus header. The descriptor is written to host memory, the payload
 * address is stored with aic_tx_set_dma() and the descriptor's own bus address
 * goes to the shared ring slot (D80: txdesc[i].ready, after packet_len and
 * packet_dma_addr; D80X2: txdesc_addr[i]). Addresses are 32 bits.
 */
const aic_tx_layout *aic_tx_layout_get(aic_tx_bus bus);

typedef enum {
    AIC_TX_OK = 0,
    AIC_TX_BAD_LENGTH,
    AIC_TX_BAD_TYPE,      /* not a data frame that carries an MSDU */
    AIC_TX_BAD_DIRECTION, /* wrong To DS/From DS bits, or four addresses */
    AIC_TX_PROTECTED,     /* the firmware encrypts, not the host */
    AIC_TX_FRAGMENT,
    AIC_TX_AMSDU,
    AIC_TX_BAD_TID,
    AIC_TX_BAD_ADDRESS,
    AIC_TX_PORT_CLOSED,
    AIC_TX_NO_STATION,
    AIC_TX_NO_CONFIRM, /* this frame needs a confirmation identifier */
    AIC_TX_NO_SPACE,
    AIC_TX_RESULTS
} aic_tx_result;

/* An 802.11 data frame, taken apart. */
typedef struct {
    uint8_t destination[6];
    uint8_t source[6];
    uint16_t ethertype;      /* below 0x600: an 802.3 length, LLC in payload */
    uint8_t tid;             /* 0..7, AIC_TID_NONE without a QoS field */
    uint8_t group;           /* destination is a group address */
    uint32_t payload_offset; /* in the 802.11 frame */
    uint32_t payload_length;
} aic_tx_msdu;

/*
 * Parses the first bytes of a data frame. head_length bytes must be readable
 * at head; 40 are enough for every header. length is the whole frame. A
 * station sends To DS frames, an access point From DS frames.
 */
aic_tx_result aic_tx_parse(const uint8_t *head, size_t head_length,
                           size_t length, int access_point, aic_tx_msdu *msdu);

/* Who the frame goes to. */
typedef struct {
    uint8_t access_point;
    uint8_t vif;
    uint8_t station;       /* firmware index; station mode: always the AP */
    uint8_t station_limit; /* AIC_REMOTE_STA or AIC_REMOTE_STA_OLD */
    uint8_t qos;           /* the peer uses WMM */
    uint8_t port_open;     /* 0: only EAPOL may leave */
    uint8_t group_delay;   /* access point: a station sleeps, use DTIM queue */
    uint8_t admission;     /* bit n: queue n needs admission control */
    uint16_t flags;        /* AIC_TXD_MORE_DATA, AIC_TXD_EOSP */
} aic_tx_route;

/* What the caller has to send. */
typedef struct {
    uint32_t prefix_length;  /* header and descriptor, already written */
    uint32_t payload_offset; /* copy (or map) this part of the 802.11 frame */
    uint32_t payload_length;
    uint32_t padding;        /* zero bytes after the payload */
    uint32_t total;
    uint8_t ac;
} aic_tx_plan;

/* TID to firmware queue; a management frame uses AIC_AC_VO. */
uint8_t aic_tx_queue(uint8_t tid);
/* The firmware treats these frames specially only when asked to confirm. */
int aic_tx_wants_confirm(const aic_tx_layout *layout, const aic_tx_msdu *msdu);
int aic_tx_mgmt_wants_confirm(const aic_tx_layout *layout, uint8_t first_byte);

/*
 * Writes bus header and descriptor of a data frame. host_id comes from
 * aic_confirm_open(), 0 when no confirmation is wanted. prefix must hold
 * bus_header + size bytes.
 */
aic_tx_result aic_tx_prepare(const aic_tx_layout *layout,
                             const aic_tx_msdu *msdu, const aic_tx_route *route,
                             uint32_t host_id, uint8_t *prefix, size_t capacity,
                             aic_tx_plan *plan);
/*
 * The same for a management frame, which is sent whole, 802.11 header
 * included. route->station may be
 * AIC_STA_NONE or, for disassociation, deauthentication and action frames to a
 * group address, the entry of the group (station_limit + vif).
 * flags: AIC_TXD_MGMT_ROBUST or AIC_TX_SHIELDED, AIC_TXD_MGMT_NO_CCK. The
 * header has the "protected" bit exactly with AIC_TX_SHIELDED.
 */
aic_tx_result aic_tx_prepare_mgmt(const aic_tx_layout *layout,
                                  const uint8_t *head, size_t head_length,
                                  size_t length, const aic_tx_route *route,
                                  uint16_t flags, uint32_t host_id,
                                  uint8_t *prefix, size_t capacity,
                                  aic_tx_plan *plan);
/*
 * A management frame to one station that has to be encrypted. The chip encrypts
 * every frame whose header has the "protected" bit, with a key from a place that
 * all stations share. The firmware puts one there when it sends an EAPOL frame to
 * a station whose port is closed, and the first data frames after a port has
 * opened: see aic_ap_ops.choose_key.
 * There are two such places. That EAPOL frame takes the one of the band. A
 * management frame with AIC_TXD_MGMT_NO_CCK, and every one of an interface with
 * the P2P flag, takes that of 5 GHz on 2.4 GHz as well, with the key of some
 * other station. So these frames go without the flag, and an interface that
 * needs them has to be an ordinary access point.
 * The frame has to bring its CCMP header and room for the MIC. The
 * firmware makes them for its own frames and those of the system. For ours it
 * would, too (AIC_TXD_MGMT_ROBUST), but it writes the CCMP header 24 bytes too
 * far, since it counts the 802.11 header twice. What leaves then has old bytes
 * of its memory for a CCMP header, and the station drops the frame or reads
 * something else in it.
 *
 * packet: 48 bits, higher for each frame with the same key, and never one that
 * the firmware uses with it: it counts from 0 and does not tell how far it is.
 * From AIC_TX_SHIELD_FIRST on there are none of its own. Its lower 32 bits are
 * high as well: a client was seen that acknowledges and then drops nearly every
 * frame while they are low, as if it compared only those with the numbers of the
 * firmware. A station has a counter of its own for management frames, so data
 * still get through; management frames of the firmware itself (block ack) do not
 * after one of ours, until the next key.
 *
 * frame: 802.11 header of 24 bytes and body, not encrypted. out must not overlap
 * it. Returns the new length, 0 if the frame is of another kind or does not fit.
 */
enum { AIC_TX_SHIELD_SIZE = 16 }; /* a frame grows by so much */
#define AIC_TX_SHIELD_FIRST ((uint64_t)1 << 40 | 0x70000000u)
size_t aic_tx_shield(uint64_t packet, const uint8_t *frame, size_t length,
                     uint8_t *out, size_t capacity);
/* Copies the payload behind the prefix and pads: USB and SDIO only. */
aic_tx_result aic_tx_finish(const aic_tx_layout *layout, const uint8_t *frame,
                            size_t length, const aic_tx_plan *plan,
                            uint8_t *out, size_t capacity);

int aic_tx_needs_zlp(size_t length, size_t packet_size);
/* New length of a finished SDIO transfer, 0 when it does not fit. */
size_t aic_sdio_tail(uint8_t *buffer, size_t length, size_t capacity);
void aic_tx_set_dma(const aic_tx_layout *layout, uint8_t *descriptor,
                    uint32_t address);

/* Transmit confirmation: body of a bus frame of type AIC_FRAME_CONFIRM. */
enum { AIC_FRAME_CONFIRM = 0x12, AIC_CONFIRM_SIZE = 8 };
enum {
    AIC_CONFIRM_DONE = 1 << 0,
    AIC_CONFIRM_RETRY = 1 << 1,
    AIC_CONFIRM_SW_RETRY = 1 << 2,
    AIC_CONFIRM_ACKED = 1 << 3
};
typedef struct {
    uint32_t status;
    uint32_t host_id;
} aic_tx_confirm;
int aic_tx_get_confirm(const uint8_t *body, size_t length,
                       aic_tx_confirm *confirm);

/* Frames that wait for their confirmation. */
enum { AIC_CONFIRM_SLOTS = 64 };
typedef struct {
    uint32_t next;
    uint32_t index[AIC_CONFIRM_SLOTS];
    void *frame[AIC_CONFIRM_SLOTS]; /* NULL: free */
} aic_confirms;
void aic_confirm_init(aic_confirms *confirms);
/* Identifier for the descriptor, 0 when all slots are in use. */
uint32_t aic_confirm_open(aic_confirms *confirms, void *frame);
/* The frame that belongs to a confirmation (or to a cancelled transfer);
 * NULL for an identifier that is not outstanding. */
void *aic_confirm_close(aic_confirms *confirms, uint32_t host_id);
/* Hands out the outstanding frames one by one, then NULL. */
void *aic_confirm_drain(aic_confirms *confirms);

/*
 * Flow control as plain counters. The firmware has no credit scheme on USB
 * and PCIe: only the number of outstanding transfers is limited. SDIO also
 * counts free firmware buffers.
 */
typedef struct {
    uint32_t limit;       /* transfers that may be outstanding */
    uint32_t reserve;     /* of these, kept for EAPOL and management */
    uint32_t low, high;   /* free transfers: stop below, start above */
    uint32_t outstanding;
    uint32_t credits;     /* free firmware buffers, SDIO only */
    uint8_t use_credits;
    uint8_t stopped;
} aic_tx_flow;
/* 0 when the values contradict each other. */
int aic_flow_init(aic_tx_flow *flow, uint32_t limit, uint32_t reserve,
                  uint32_t low, uint32_t high, int use_credits);
/* Takes one transfer; urgent frames ignore the water marks. */
int aic_flow_take(aic_tx_flow *flow, int urgent);
/* A transfer completed. 1: the stopped queue may start again. */
int aic_flow_give(aic_tx_flow *flow);
void aic_flow_credits(aic_tx_flow *flow, uint32_t credits);
/* Usable buffers from the SDIO flow-control register. */
uint32_t aic_sdio_credits(uint8_t reg, int masked);

#ifdef __cplusplus
}
#endif
