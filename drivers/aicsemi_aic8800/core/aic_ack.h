/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Fewer TCP acknowledgements on the air. A download is answered with one small
 * frame for every second segment, and each of them competes with the data for
 * the channel. An acknowledgement covers all earlier ones, so one that has not
 * left yet can be replaced by the next. The vendor's drivers do this too
 * (aicwf_tcp_ack.c: every tenth, or after 5 ms).
 *
 * Other than there, everything that means more than "received so far" leaves at
 * once and in full number: duplicates (the sender counts them to find a loss),
 * selective acknowledgements, window updates, congestion marks, and the start
 * and end of a connection. IPv6 is handled like IPv4.
 *
 * No OS calls, no allocation; the caller serializes. Times are in us and may
 * wrap.
 */
#pragma once
#include "aic_types.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AIC_ACK_FLOWS = 16,
    AIC_ACK_FRAME = 160 /* 802.11, LLC, IPv6 and TCP with timestamps: 118 */
};
#define AIC_ACK_IDLE 0xffffffffu

typedef struct {
    uint8_t used, held, due, pushed;
    uint8_t key[37]; /* IP version, addresses and ports, as we send them */
    uint8_t priority;
    uint16_t window;   /* of the last one that was seen */
    uint32_t number;   /* the highest acknowledgement seen */
    uint32_t push;     /* leave at once when this has been reached */
    uint32_t waiting;  /* acknowledgements since the last that left */
    uint32_t held_at;  /* when the first of them came */
    uint32_t seen_at;
    uint32_t length;
    uint8_t frame[AIC_ACK_FRAME];
} aic_ack_flow;

typedef struct {
    uint32_t every;   /* at most this many become one; 0 or 1: off */
    uint32_t hold_us; /* the longest delay */
    aic_ack_flow flow[AIC_ACK_FLOWS];
    /* Plain acknowledgements offered, never sent, sent late by aic_ack_take. */
    uint32_t seen, dropped, taken;
} aic_ack;

void aic_ack_init(aic_ack *ack, uint32_t every, uint32_t hold_us);
/* Forgets everything, also what is held: the link has ended. */
void aic_ack_reset(aic_ack *ack);

/*
 * A frame that is about to be sent. The IP packet begins at offset; length is
 * that of the whole frame. Frames longer than AIC_ACK_FRAME need not be
 * offered. Returns 1 when the frame has been taken: it counts as sent. 0: send
 * it now, then ask aic_ack_take() for one that has become due.
 */
int aic_ack_offer(aic_ack *ack, const uint8_t *frame, uint32_t length,
                  uint32_t offset, uint16_t ethertype, uint8_t priority,
                  uint32_t now);
/*
 * An IP packet from the peer; only the headers are read. The end of a message
 * (PSH) is acknowledged without delay.
 */
void aic_ack_received(aic_ack *ack, const uint8_t *packet, uint32_t length,
                      uint16_t ethertype);
/* Copies a frame whose time has come; returns its length, 0: none. */
uint32_t aic_ack_take(aic_ack *ack, uint32_t now, uint8_t out[AIC_ACK_FRAME],
                      uint8_t *priority);
/* us until aic_ack_take() has one, AIC_ACK_IDLE when nothing is held. */
uint32_t aic_ack_wait(const aic_ack *ack, uint32_t now);

#ifdef __cplusplus
}
#endif
