/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800: one request channel for several state machines.
 *
 * The firmware handles one request at a time. aic_sta, aic_ap and aic_p2p each
 * keep that rule for themselves only; when more than one of them runs, their
 * send callbacks go through this gate. It holds at most one request per
 * client and knows whose request a confirmation answers, which the message
 * itself does not tell (MM_ADD_IF_CFM looks the same for all of them).
 *
 * A client's own time limit starts when it calls aic_share_send, so it
 * includes the wait for the others. The caller serialises all calls.
 */
#pragma once
#include "aic_msg.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { AIC_SHARE_CLIENTS = 5, AIC_SHARE_NOBODY = 0xff };

/* As in aic_sta_ops: 0 when the request cannot be sent. */
typedef int (*aic_share_send_fn)(void *owner, uint16_t id, uint16_t confirm,
                                 const uint8_t *payload, size_t length);

typedef struct {
    aic_share_send_fn send;
    void *owner;
    uint8_t busy;
    uint8_t client; /* whose request is outstanding */
    uint8_t lost;   /* bit n: a held request of client n was refused */
    uint16_t confirm;
    struct {
        uint8_t used;
        uint16_t id, confirm, length;
        uint8_t payload[AIC_REQUEST_MAX];
    } held[AIC_SHARE_CLIENTS];
} aic_share;

void aic_share_init(aic_share *share, aic_share_send_fn send, void *owner);
/* Sends at once or holds the request; 0 when the bus refuses it, or when this
 * client already has one here. confirm 0: nobody waits for an answer. */
int aic_share_send(aic_share *share, unsigned client, uint16_t id,
                   uint16_t confirm, const uint8_t *payload, size_t length);
/*
 * Call it with the id of every message before the message goes to the clients.
 * Returns the client that waits for it, AIC_SHARE_NOBODY for an indication or
 * a late confirmation. The next held request leaves during the call. Check
 * lost afterwards: such a client needs its on_bus_error.
 */
unsigned aic_share_receive(aic_share *share, uint16_t id);
/* The client gives up (stopped or failed): forget what is held for it. An
 * outstanding request still blocks the others until it is answered. */
void aic_share_forget(aic_share *share, unsigned client);

#ifdef __cplusplus
}
#endif
