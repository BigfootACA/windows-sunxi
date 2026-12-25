/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What the receiver does, second by second while there is traffic: how the
 * AP modulates and aggregates, how much of it is lost in the air, and whether
 * the frames then wait in the chip or on the bus. No allocation and no OS
 * calls; the host tests use it as it is.
 */
#pragma once
#include "../core/aic_msg.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AIC_METER_US = 1000000, /* the length of an interval */
    AIC_METER_GAP_US = 5000, /* a longer pause between transfers is counted */
    AIC_METER_FORMATS = 6,
    AIC_METER_WIDTHS = 3,
    AIC_METER_MCS = 12,
    AIC_METER_SIZES = 6,
    AIC_METER_SAMPLES = 16
};

typedef struct {
    uint32_t us;     /* length of the interval */
    uint32_t frames; /* data frames to us, as they arrived */
    uint64_t bytes;  /* of them, with 802.11 headers */
    /* 802.11a/b/g, HT, VHT, HE for us alone, HE for several, other HE. */
    uint32_t format[AIC_METER_FORMATS];
    uint32_t width[AIC_METER_WIDTHS];
    uint32_t mcs[AIC_METER_MCS]; /* not of 802.11a/b/g */
    uint32_t short_guard, ldpc, two_streams;
    uint32_t agreed;  /* under a block ack agreement */
    uint32_t amsdu;
    uint32_t retried; /* the AP sent it again */
    uint32_t air_us;  /* how long the payload took at its rate */
    /*
     * A row is what one transmission carried. The descriptor numbers the
     * frames of an A-MPDU; a number that is missing between two others was
     * lost in the air. size: rows of 1, 2-4, 5-8, 9-16, 17-32 and more.
     */
    uint32_t rows, longest_row, lost_in_rows;
    uint32_t size[AIC_METER_SIZES];
    /* By sequence number, as they arrive and before they are put in order: a
     * frame behind a newer one, and numbers missing in front of a frame. One
     * that is only late counts in both; what is lost is in aic_rx_order. */
    uint32_t out_of_order, holes;
    /* Bus transfers, and the pauses between them. */
    uint32_t transfers, largest_transfer, longest_gap_us, gaps, gap_us;
    /* From the reception by the chip to us, above the shortest; of the frames
     * that say when that was, see AIC_ROW_SHORT. */
    uint32_t lag_average_us, lag_most_us;
    /* Some frames in a row: number | A-MPDU << 6, sequence number, clock of the
     * chip in us or 0. */
    uint32_t samples;
    uint32_t sample_row[AIC_METER_SAMPLES];
    uint32_t sample_sequence[AIC_METER_SAMPLES];
    uint32_t sample_us[AIC_METER_SAMPLES];
} aic_meter_values;

/*
 * The AP changes between long and short rows, for reasons of its own as far as
 * is known. This keeps the last rows, so that a change can be told together
 * with what came right before it.
 *
 * A row counts by its length on the air, that is with the frames that were
 * lost in it; those behind the last one that arrived remain unknown. Short is
 * up to 13. It changes to short when 16 in a row are, after a time of long
 * ones. Long is more than 16, but the AP sends lost frames again in rows of
 * their own, so that also at full speed every third row is short: it changes
 * to long with a long row when at least half of the 16 from there on are.
 * Whatever is in between counts for neither. A new link begins with short.
 *
 * The chip tells the time only with the last frame of a transmission; in the
 * others, and when that one is lost, the field is 0.
 */
enum {
    AIC_ROW_SHORT = 13,
    AIC_ROW_LONG = 16,
    AIC_ROW_RUN = 16,
    AIC_ROW_BEFORE = 8,
    AIC_ROWS_KEPT = AIC_ROW_RUN + AIC_ROW_BEFORE,
    AIC_ROW_NONE = 255
};
typedef struct {
    uint64_t at;   /* us, when its transfer came */
    uint32_t chip; /* the clock of the chip at its end, us; 0: unknown */
    uint32_t gap;  /* since the end of the row before, us; 0: unknown */
    uint32_t rate; /* of its first frame, kbit/s; 0: unknown */
    uint32_t bytes;
    uint8_t frames, missing;
    uint8_t first_missing; /* its number, AIC_ROW_NONE */
    uint8_t retried;
    uint8_t mcs;       /* AIC_ROW_NONE: 802.11a/b/g or unknown */
    uint8_t in_flight; /* our own transfers under way when we looked at it */
} aic_meter_row;
typedef struct {
    uint32_t number; /* 1 is the first change of this link */
    uint8_t is_long; /* what it has changed to */
    uint8_t before;  /* so many of row[] are valid, the oldest first */
    uint64_t at;     /* us, when the first row after the change came */
    uint32_t chip;   /* the clock of the chip at its end; 0: unknown */
    /* The 16 rows from there on; us: between the ends of the first and the last,
     * 0: unknown. */
    uint32_t us, frames, missing, bytes;
    aic_meter_row row[AIC_ROW_BEFORE];
} aic_meter_change;

typedef struct {
    aic_meter_values now;
    uint64_t start, last; /* us; the interval and its last transfer */
    uint64_t air_ns;
    uint32_t in_transfer; /* bytes of the transfer under way */
    uint8_t row, group, in_row;
    uint8_t agreements; /* one bit for each TID, since the link is up */
    uint8_t known;      /* newest[] is valid, one bit for each TID */
    uint16_t newest[8];
    uint32_t lags; /* frames with the time in this interval */
    uint32_t lag_base;
    int32_t lag_least, lag_most;
    long long lag_sum;
    /* For the changes; not divided into intervals. */
    aic_meter_row kept[AIC_ROWS_KEPT]; /* a ring by number */
    aic_meter_row open;                /* the row under way; frames 0: none */
    uint8_t open_group, open_row;
    uint8_t is_long, changed;
    uint32_t rows; /* that have ended on this link */
    uint32_t last_chip;
    uint32_t in_flight; /* the caller sets it before each frame */
    aic_meter_change change;
} aic_meter;

/* A new link. */
void aic_meter_reset(aic_meter *meter);
/*
 * A data frame to us with its descriptor; now is in microseconds. Returns the
 * TID + 1 if this is its first frame under a block ack agreement, else 0.
 */
int aic_meter_frame(aic_meter *meter, const uint8_t *data, size_t length,
                    uint64_t now);
/*
 * The end of a bus transfer. Returns 1 when an interval is over; values are
 * those of it then. A pause ends an interval as well.
 */
int aic_meter_transfer(aic_meter *meter, uint64_t now,
                       aic_meter_values *values);
/* 1: the rows have changed since the last call. */
int aic_meter_take_change(aic_meter *meter, aic_meter_change *change);

#ifdef __cplusplus
}
#endif
