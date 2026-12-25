/* SPDX-License-Identifier: GPL-2.0-only */
#include "aic_share.h"
#include <string.h>

void aic_share_init(aic_share *share, aic_share_send_fn send, void *owner)
{
    memset(share, 0, sizeof(*share));
    share->send = send;
    share->owner = owner;
}

static int transmit(aic_share *share, unsigned client, uint16_t id,
                    uint16_t confirm, const uint8_t *payload, size_t length)
{
    /* Before the call: the answer may arrive before send returns. */
    if (confirm) {
        share->busy = 1;
        share->client = (uint8_t)client;
        share->confirm = confirm;
    }
    if (share->send(share->owner, id, confirm, payload, length))
        return 1;
    if (confirm)
        share->busy = 0;
    return 0;
}

int aic_share_send(aic_share *share, unsigned client, uint16_t id,
                   uint16_t confirm, const uint8_t *payload, size_t length)
{
    if (client >= AIC_SHARE_CLIENTS || length > AIC_REQUEST_MAX ||
        (length && !payload) || share->held[client].used)
        return 0;
    if (!share->busy)
        return transmit(share, client, id, confirm, payload, length);
    share->held[client].used = 1;
    share->held[client].id = id;
    share->held[client].confirm = confirm;
    share->held[client].length = (uint16_t)length;
    if (length)
        memcpy(share->held[client].payload, payload, length);
    return 1;
}

unsigned aic_share_receive(aic_share *share, uint16_t id)
{
    unsigned client, i;

    if (!share->busy || id != share->confirm)
        return AIC_SHARE_NOBODY;
    client = share->client;
    share->busy = 0;
    /* The others first, so that nobody can keep the channel. */
    for (i = 1; i <= AIC_SHARE_CLIENTS && !share->busy; i++) {
        unsigned next = (client + i) % AIC_SHARE_CLIENTS;

        if (!share->held[next].used)
            continue;
        share->held[next].used = 0;
        if (!transmit(share, next, share->held[next].id,
                      share->held[next].confirm, share->held[next].payload,
                      share->held[next].length))
            share->lost |= (uint8_t)(1u << next);
        /* It may have been a key. */
        memset(share->held[next].payload, 0, share->held[next].length);
    }
    return client;
}

void aic_share_forget(aic_share *share, unsigned client)
{
    if (client >= AIC_SHARE_CLIENTS)
        return;
    memset(&share->held[client], 0, sizeof(share->held[client]));
    share->lost &= (uint8_t)~(1u << client);
}
