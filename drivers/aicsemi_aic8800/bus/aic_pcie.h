/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The PCIe side of the AIC8800D80 and the AIC8800D80X2: address windows,
 * loading through the chip's DMA engine, and the memory that the driver and
 * the running firmware share.
 *
 * Register numbers, layouts and sequences follow the vendor's drivers for
 * these chips (radxa-pkg/aic8800, src/PCIE: aicwf_pcie_api.c, aicwf_pcie.c,
 * pcie_host.c, ipc_shared.h, rwnx_irqs.c, rwnx_platform.c; Copyright (C)
 * RivieraWaves, AICSemi). There is one driver for each chip; the one for the
 * D80 is the older of the two.
 *
 * No locks and no global state. Everything that the chip writes is checked
 * before it is used.
 */
#pragma once
#include "../core/aic_data.h"
#include "../core/aic_rx.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AIC_PCIE_BARS = 3,
    AIC_PCIE_MESSAGES = 96, /* buffers for messages from the firmware */
    AIC_PCIE_RECEIVES = 255,
    AIC_PCIE_DEBUGS = 32,
    AIC_PCIE_RADARS = 16,
    AIC_PCIE_VECTORS = 8,
    AIC_PCIE_SLOTS_MAX = 250, /* transmit descriptors of the D80X2 */

    AIC_PCIE_MESSAGE_SIZE = 1036,
    AIC_PCIE_RECEIVE_SIZE = 2048,
    AIC_PCIE_BOUNCE_SIZE = 1024,
    /* A frame longer than one receive buffer continues in the next ones; the
     * longest A-MSDU has 11454 bytes. */
    AIC_PCIE_FRAME_MAX = 16384,
    /* 16 bytes in front of the parameters, as on USB. */
    AIC_PCIE_MESSAGE_FRAME = 16,
    AIC_PCIE_SEND_PARAMETERS = 500,
    AIC_PCIE_SEND_MAX = AIC_PCIE_MESSAGE_FRAME + AIC_PCIE_SEND_PARAMETERS
};

/* What aic_pcie_interrupt() returns. */
enum {
    AIC_PCIE_IRQ_MESSAGE = 1 << 0,
    AIC_PCIE_IRQ_RECEIVED = 1 << 1,
    AIC_PCIE_IRQ_SENT = 1 << 2,
    AIC_PCIE_IRQ_ERROR = 1 << 3 /* the firmware has crashed */
};
#define AIC_PCIE_GONE 0xffffffffu /* every read fails: no device */

typedef enum {
    AIC_PCIE_OK = 0,
    AIC_PCIE_UNSUPPORTED, /* not the memory areas that this chip has */
    AIC_PCIE_NO_MEMORY,
    AIC_PCIE_WINDOW,      /* a window does not show the chip's registers */
    AIC_PCIE_DMA,         /* the chip does not reach host memory, or stalled */
    AIC_PCIE_LOST,
    AIC_PCIE_NOT_READY,   /* the firmware did not start */
    AIC_PCIE_INVALID
} aic_pcie_status;

/* Memory that the chip accesses as well, at a 32-bit bus address. */
typedef struct {
    uint8_t *bytes;
    uint32_t address;
} aic_pcie_buffer;

typedef struct {
    /* 32-bit registers of a memory area. A write reaches the device after all
     * writes to memory before it; memory is read after a read before it. */
    uint32_t (*read)(void *context, unsigned bar, uint32_t offset);
    void (*write)(void *context, unsigned bar, uint32_t offset,
                  uint32_t value);
    /* The configuration space, 0 to 0xfff. */
    uint32_t (*config_read)(void *context, uint32_t offset);
    void (*config_write)(void *context, uint32_t offset, uint32_t value);
    void (*delay)(void *context, uint32_t microseconds);
    /* Keeps the order of reads and writes of memory. */
    void (*barrier)(void *context);
    /* Zeroed memory, aligned to 64 bytes; 0: success. The caller frees it. */
    int (*allocate)(void *context, uint32_t size, aic_pcie_buffer *buffer);
    /*
     * One message, in the format of USB (header, then a response or a transmit
     * confirmation), or one data frame with its descriptor. Valid during the
     * call, which comes from aic_pcie_receive().
     */
    void (*message)(void *context, const uint8_t *frame, uint32_t length);
    void (*data)(void *context, const uint8_t *frame, uint32_t length);
} aic_pcie_ops;

typedef struct {
    uint32_t messages, confirmations, prints, bad_messages;
    uint32_t frames, long_frames, bad_frames;
    uint32_t sent, bad_counts; /* counters of the D80X2 that cannot be */
} aic_pcie_counters;

typedef struct aic_pcie_chip aic_pcie_chip;

typedef struct {
    const aic_pcie_ops *ops;
    void *context;
    const aic_pcie_chip *chip;
    const aic_tx_layout *layout;
    uint32_t bar_size[AIC_PCIE_BARS];
    uint8_t windowed; /* one memory area with windows, not three */
    uint8_t gone;
    uint8_t running;  /* the firmware has been started */

    /* aic_pcie_load_receive() returns this. */
    uint16_t reply_id, reply_length;
    uint8_t reply[8];

    /* Used by aic_pcie_receive() only. */
    uint32_t next_message, next_receive, received;
    uint32_t parts, part_total, part_filled;
    uint32_t subframe, subframe_start;
    /* Used by aic_pcie_transmit() and aic_pcie_transmitted() only. */
    uint32_t next_slot, oldest_slot, outstanding, transmitted;

    aic_pcie_counters counters;
    aic_pcie_buffer bounce, pattern;
    aic_pcie_buffer messages[AIC_PCIE_MESSAGES];
    aic_pcie_buffer receives[AIC_PCIE_RECEIVES];
    aic_pcie_buffer descriptors[AIC_PCIE_RECEIVES];
    aic_pcie_buffer debugs[AIC_PCIE_DEBUGS];
    aic_pcie_buffer radars[AIC_PCIE_RADARS];
    aic_pcie_buffer vectors[AIC_PCIE_VECTORS];
    uint8_t message[AIC_PCIE_MESSAGE_FRAME + 1024];
    uint8_t frame[AIC_PCIE_FRAME_MAX];
} aic_pcie;

/* bus: AIC_TX_PCIE or AIC_TX_PCIE_X2. bar_size: 0 for an area that is not
 * there. Allocates all buffers that the chip uses, except those to send. */
aic_pcie_status aic_pcie_init(aic_pcie *p, const aic_pcie_ops *ops,
                              void *context, aic_tx_bus bus,
                              const uint32_t bar_size[AIC_PCIE_BARS]);
/*
 * Takes over a chip in whatever state it is: sets up the windows, halts its
 * Wi-Fi processor, checks that registers and DMA work, and prepares the shared
 * memory. Then aic_load() loads and starts the firmware.
 */
aic_pcie_status aic_pcie_open(aic_pcie *p);

/*
 * send and receive of aic_load_ops. PCIe has no boot ROM to talk to, so these
 * carry out the requests. The context is a structure whose first member is a
 * pointer to the aic_pcie. A start waits until the firmware is ready.
 */
int aic_pcie_load_send(void *context, uint16_t request, const uint8_t *payload,
                       uint16_t length);
int aic_pcie_load_receive(void *context, uint16_t *id, uint8_t *payload,
                          uint16_t capacity, uint16_t *received);

/* The reasons for an interrupt, which it acknowledges; 0: it was another
 * device. Touches nothing but registers, for the interrupt routine. */
uint32_t aic_pcie_interrupt(const aic_pcie *p);
/* Hands on at most limit messages and at most limit data frames.
 * 1: there may be more, 0: no more, -1: the device is gone. */
int aic_pcie_receive(aic_pcie *p, unsigned limit);

/* The length of the parameters of such a message, or -1 when it is not one
 * that fits into the mailbox. */
int aic_pcie_message_size(const uint8_t *frame, uint32_t length);

/* Tells the firmware of a frame that has been built with aic_tx_prepare() for
 * this chip, its payload right behind it. Returns the slot, or -1 when all are
 * in use. */
int aic_pcie_transmit(aic_pcie *p, uint8_t *frame, uint32_t address,
                      uint32_t length);
/* The next slot that the chip has finished with, in order, or -1. */
int aic_pcie_transmitted(aic_pcie *p);
/*
 * Puts a message in the format of USB into the mailbox. There is one mailbox,
 * and the firmware does not tell when it has read it: the vendor sends the
 * next message after the answer to the one before.
 */
aic_pcie_status aic_pcie_send_message(aic_pcie *p, const uint8_t *frame,
                                      uint32_t length);

/* Halts the Wi-Fi processor and its interrupts, then keeps the chip from
 * accessing host memory. aic_pcie_open() is needed to use it again. */
void aic_pcie_close(aic_pcie *p);

#ifdef __cplusplus
}
#endif
