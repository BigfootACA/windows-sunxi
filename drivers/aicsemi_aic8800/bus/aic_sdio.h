/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AIC8800 on SDIO: registers, FIFO transfers, flow control and the message
 * channel, for the boot ROM and for the running firmware.
 *
 * The protocol follows the vendor driver (radxa-pkg/aic8800, SDIO tree;
 * Copyright (C) RivieraWaves, AICSemi) and the driver submitted to the Linux
 * kernel. aic_sdio.c says where the two differ and which one it follows.
 *
 * No allocation and no global state. The caller supplies the bus, the queues
 * and two buffers, and serialises all calls on one aic_sdio. Everything
 * except the delays and the bus requests themselves returns at once: when
 * the card has no room, aic_sdio_run() says when to try again.
 */
#pragma once
#include "../chip/aic_load.h"
#include "../core/aic_data.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AIC_SDIO_BLOCK = 512,
    AIC_SDIO_BLOCKS_MAX = 0x70, /* most that one status value can announce */
    AIC_SDIO_BATCH = 32,        /* data frames in one transfer */
    AIC_SDIO_MESSAGE_MAX = 1536,
    /* Sizes of the two buffers. */
    AIC_SDIO_RECEIVE_SIZE = AIC_SDIO_BLOCKS_MAX * AIC_SDIO_BLOCK,
    AIC_SDIO_SEND_SIZE = AIC_SDIO_BATCH * AIC_TX_FRAME_MAX + AIC_SDIO_BLOCK,

    AIC_SDIO_POLL_US = 10000,   /* see aic_sdio.interrupt_partial */
    AIC_SDIO_ACTIVE_US = 30000, /* awake for so long after the last use */
    AIC_SDIO_IDLE = 0x7fffffff  /* aic_sdio_run(): nothing to wait for */
};

/* The bus. Callbacks return 0 on success. */
typedef struct {
    /* One register (CMD52). Function 0 is the common area of the card. */
    int (*read)(void *context, uint8_t function, uint32_t address,
                uint8_t *value);
    int (*write)(void *context, uint8_t function, uint32_t address,
                 uint8_t value);
    /*
     * The FIFO at a fixed address (CMD53). length is either a multiple of
     * AIC_SDIO_BLOCK, for block mode, or a multiple of 4 below it, for byte
     * mode. data points into the buffers given to aic_sdio_init(), at a
     * multiple of AIC_SDIO_BLOCK.
     */
    int (*fifo_read)(void *context, uint8_t function, uint32_t address,
                     uint8_t *data, uint32_t length);
    int (*fifo_write)(void *context, uint8_t function, uint32_t address,
                      const uint8_t *data, uint32_t length);
    /* Set the block length of a function to AIC_SDIO_BLOCK and enable it. */
    int (*enable)(void *context, uint8_t function);
    void (*delay)(void *context, uint32_t microseconds);

    /* The queues. message: the message queue, otherwise data. */
    uint32_t (*queued)(void *context, int message);
    /* Take the first frame out of a queue. It stays valid until sent(). */
    const uint8_t *(*take)(void *context, int message, uint32_t *length);
    /* The oldest frame that was taken has gone out, or status is not 0. */
    void (*sent)(void *context, int message, int status);
    /* One transfer from the card, for aic_split_init(AIC_SPLIT_SDIO). */
    void (*received)(void *context, const uint8_t *data, uint32_t length);
} aic_sdio_ops;

/* Register addresses; AIC_SDIO_NONE where a chip has no such register. */
enum { AIC_SDIO_NONE = 0xff };
typedef struct {
    uint8_t length;      /* byte mode: words that wait in the FIFO */
    uint8_t interrupt;   /* enables interrupts to the host */
    uint8_t awake;       /* boot ROM: bit 4 confirms a wake-up */
    uint8_t wakeup;
    uint8_t credits;     /* free buffers of the firmware */
    uint8_t block;       /* first generation: register block */
    uint8_t byte_mode;   /* 1 turns byte mode off */
    uint8_t status;      /* blocks that wait in the FIFO */
    uint8_t write_fifo, read_fifo;
} aic_sdio_registers;

typedef struct {
    aic_sdio_registers registers;
    uint8_t v3;               /* second generation, one function only */
    uint8_t rom_function;     /* carries the messages of the boot ROM */
    uint8_t credit_mask;
    uint8_t wakeup_value;
    uint8_t message_credits;  /* messages need free buffers as well */
    uint8_t layout;           /* aic_tx_bus */
} aic_sdio_chip;

/* NULL for a chip that does not exist with SDIO. */
const aic_sdio_chip *aic_sdio_chip_get(uint8_t chip);

typedef struct {
    uint32_t received, received_bytes;   /* transfers */
    uint32_t sent_messages, sent_frames, sent_transfers;
    uint32_t empty;        /* interrupts without data */
    uint32_t other;        /* status with the bit for other interrupts */
    uint32_t bad_length;   /* announced lengths that cannot be */
    uint32_t bad_frames;   /* frames from the queues that were not sent */
    uint32_t no_credit;    /* times the card had no room */
    uint32_t errors;       /* failed bus requests */
    uint32_t wake_failed;  /* the card did not confirm a wake-up */
} aic_sdio_counters;

typedef struct {
    const aic_sdio_ops *ops;
    void *context;
    const aic_sdio_chip *chip;
    uint8_t *receive, *send;

    uint8_t running;      /* the firmware runs, not the boot ROM */
    uint8_t started, failed;
    uint8_t awake;
    uint8_t power_save;   /* set by the caller; off, as in the vendor's build */
    uint8_t message_pending;
    uint8_t idle;
    /*
     * The card did not accept the write that enables the interrupts of both
     * functions. Then aic_sdio_run() asks to be called every
     * AIC_SDIO_POLL_US and looks for data each time.
     */
    uint8_t interrupt_partial;
    uint8_t errors_in_row;
    uint8_t more;         /* look for data although no interrupt came */
    uint8_t stalled;      /* looks in a row at data that cannot be read */
    uint32_t message_length;
    uint32_t attempts;    /* for free buffers */
    aic_sdio_counters counters;
    uint8_t message[AIC_SDIO_MESSAGE_MAX];
} aic_sdio;

/* The buffers have the sizes AIC_SDIO_RECEIVE_SIZE and AIC_SDIO_SEND_SIZE. */
int aic_sdio_init(aic_sdio *s, const aic_sdio_ops *ops, void *context,
                  uint8_t chip, uint8_t *receive, uint8_t *send);

/* Set up the functions of the card and enable its interrupts. 0: success. */
int aic_sdio_start(aic_sdio *s);
/* The same again, for the firmware that has just been started. */
int aic_sdio_firmware_started(aic_sdio *s);
/* Ends the use of the card; works for a card that is gone as well. A message
 * that waits for room is completed with a status other than 0. */
void aic_sdio_stop(aic_sdio *s);

/*
 * Do what there is to do: with interrupt set, or if it has to poll, look for
 * data from the card; then send one message or one batch of data. Returns
 * after how many microseconds to call again unless something happens before,
 * 0 for at once, or -1 when the card does not work any more.
 *
 * A message waits for room as long as it takes: this code has no clock, and
 * the timeout of the command shows a firmware that does not take any. A
 * message counts as sent once it is in the card, not once it is answered.
 */
int32_t aic_sdio_run(aic_sdio *s, int interrupt);

/* Length of a transfer that holds length bytes and an end mark, or 0. */
uint32_t aic_sdio_close(uint8_t *buffer, uint32_t length, uint32_t capacity,
                        int message);

/*
 * aic_load_ops for the boot ROM: send() and receive() take an aic_sdio_loader
 * as their context. The caller adds delay() and image() of its own, whose
 * context has the aic_sdio_loader as its first member.
 */
typedef struct {
    aic_sdio *sdio;
    /* Wait for the card's interrupt, but not longer than this. */
    void (*wait)(void *context, uint32_t microseconds);
    void *context;
    aic_split split;
    uint32_t dropped; /* malformed or unexpected frames */
} aic_sdio_loader;

void aic_sdio_loader_init(aic_sdio_loader *loader, aic_sdio *sdio,
                          void (*wait)(void *, uint32_t), void *context);
int aic_sdio_load_send(void *context, uint16_t request, const uint8_t *payload,
                       uint16_t length);
int aic_sdio_load_receive(void *context, uint16_t *id, uint8_t *payload,
                          uint16_t capacity, uint16_t *received);

#ifdef __cplusplus
}
#endif
