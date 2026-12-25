/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "meter.h"
#include "../core/aic_data.h"
#include "../core/aic_rx.h"
#include <string.h>

enum {
    HEADER = 24,
    FIRST_SAMPLE = 64, /* the start of an interval may be untypical */
    AGREED = 0x20,     /* flags of the descriptor */
    AMSDU = 0x01,
    SEQUENCES = 4096
};

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}
void aic_meter_reset(aic_meter *m)
{
    memset(m, 0, sizeof(*m));
}
static void end_row(aic_meter *m)
{
    /* Without the lost ones: what is behind the last frame is not known. */
    const uint32_t n = m->in_row;
    if (!n)
        return;
    m->now.rows++;
    if (n > m->now.longest_row)
        m->now.longest_row = n;
    m->now.size[n < 2 ? 0 : n < 5 ? 1 : n < 9 ? 2 : n < 17 ? 3 : n < 33 ? 4
                                                                      : 5]++;
    m->in_row = 0;
}
static void count_row(aic_meter *m, const uint8_t *data)
{
    const uint8_t row = data[3] & 0x3f, group = data[3] >> 6;

    if (m->in_row && group == m->group && row > m->row)
        m->now.lost_in_rows += row - m->row - 1u;
    else
        end_row(m);
    m->row = row;
    m->group = group;
    if (m->in_row < 0xff)
        m->in_row++;
}
static uint32_t row_length(const aic_meter_row *r)
{
    return (uint32_t)r->frames + r->missing;
}
static void tell_change(aic_meter *m)
{
    const uint32_t first = m->rows - AIC_ROW_RUN;
    aic_meter_change *c = &m->change;
    const aic_meter_row *r = &m->kept[first % AIC_ROWS_KEPT];
    uint32_t i;

    m->is_long = !m->is_long;
    m->changed = 1;
    c->number++;
    c->is_long = m->is_long;
    c->at = r->at;
    c->chip = r->chip;
    c->us = m->kept[(m->rows - 1) % AIC_ROWS_KEPT].chip;
    c->us = c->us && r->chip ? c->us - r->chip : 0;
    c->frames = c->missing = c->bytes = 0;
    for (i = first; i != m->rows; i++) {
        r = &m->kept[i % AIC_ROWS_KEPT];
        c->frames += r->frames;
        c->missing += r->missing;
        c->bytes += r->bytes;
    }
    c->before = (uint8_t)(first < AIC_ROW_BEFORE ? first : AIC_ROW_BEFORE);
    memset(c->row, 0, sizeof(c->row));
    for (i = 0; i < c->before; i++)
        c->row[i] = m->kept[(first - c->before + i) % AIC_ROWS_KEPT];
}
static void keep_row(aic_meter *m)
{
    uint32_t i, shorts = 0, longs = 0;

    if (m->open.chip && m->last_chip)
        m->open.gap = m->open.chip - m->last_chip;
    m->last_chip = m->open.chip;
    m->kept[m->rows++ % AIC_ROWS_KEPT] = m->open;
    m->open.frames = 0;
    if (m->rows < AIC_ROW_RUN)
        return;
    for (i = m->rows - AIC_ROW_RUN; i != m->rows; i++) {
        const uint32_t n = row_length(&m->kept[i % AIC_ROWS_KEPT]);
        shorts += n <= AIC_ROW_SHORT;
        longs += n > AIC_ROW_LONG;
    }
    i = row_length(&m->kept[(m->rows - AIC_ROW_RUN) % AIC_ROWS_KEPT]);
    if (m->is_long ? shorts == AIC_ROW_RUN
                   : i > AIC_ROW_LONG && 2 * longs >= AIC_ROW_RUN)
        tell_change(m);
}
static void follow_row(aic_meter *m, const uint8_t *data, uint32_t chip,
                       uint32_t bytes, int retried, uint64_t now)
{
    const uint8_t number = data[3] & 0x3f, group = data[3] >> 6;
    aic_meter_row *r = &m->open;
    uint8_t expected = 0;

    if (r->frames && group == m->open_group && number > m->open_row) {
        expected = (uint8_t)(m->open_row + 1);
    } else {
        aic_station_info how;
        if (r->frames)
            keep_row(m);
        memset(r, 0, sizeof(*r));
        r->at = now;
        r->rate =
            100 * aic_get_receive_rate(data + AIC_RECEIVE_VECTOR_OFFSET, &how);
        r->mcs = AIC_ROW_NONE;
        if (r->rate && how.format >= 2)
            r->mcs = how.mcs;
        r->first_missing = AIC_ROW_NONE;
        r->in_flight = (uint8_t)(m->in_flight < 255 ? m->in_flight : 255);
    }
    if (number > expected) {
        r->missing = (uint8_t)(r->missing + number - expected);
        if (r->first_missing == AIC_ROW_NONE)
            r->first_missing = expected;
    }
    r->frames++;
    r->bytes += bytes;
    if (chip)
        r->chip = chip;
    r->retried = (uint8_t)(r->retried + (retried != 0));
    m->open_group = group;
    m->open_row = number;
}
int aic_meter_take_change(aic_meter *m, aic_meter_change *change)
{
    if (!m->changed)
        return 0;
    m->changed = 0;
    *change = m->change;
    return 1;
}
static void count_vector(aic_meter *m, const uint8_t *v, uint32_t bytes)
{
    static const uint8_t formats[9] = {0, 0, 1, 1, 2, 3, 4, 5, 5};
    aic_meter_values *n = &m->now;
    aic_station_info how;
    const uint32_t rate = aic_get_receive_rate(v, &how);

    if (!rate)
        return;
    n->format[formats[how.format]]++;
    if (how.width < AIC_METER_WIDTHS)
        n->width[how.width]++;
    m->air_ns += (uint64_t)bytes * 80000 / rate;
    if (how.format < 2)
        return;
    if (how.mcs < AIC_METER_MCS)
        n->mcs[how.mcs]++;
    if (how.streams > 1)
        n->two_streams++;
    /* HE: 0.8 us, the shortest of its three. */
    if (how.format > 4 ? !how.guard : how.guard)
        n->short_guard++;
    if (how.format > 4 && (v[7] & 0x80))
        n->ldpc++;
}
static void count_sequence(aic_meter *m, uint32_t sequence, uint8_t tid)
{
    const uint8_t bit = (uint8_t)(1u << tid);
    const uint32_t ahead = (sequence - m->newest[tid]) & (SEQUENCES - 1);

    if (m->known & bit) {
        /* Further frames of an A-MSDU repeat the number. */
        if (!ahead)
            return;
        if (ahead >= SEQUENCES / 2) {
            m->now.out_of_order++;
            return;
        }
        m->now.holes += ahead - 1;
    }
    m->known |= bit;
    m->newest[tid] = (uint16_t)sequence;
}
static void count_lag(aic_meter *m, uint32_t chip, uint64_t now)
{
    /* The clocks differ by an unknown amount; only its change counts. */
    const uint32_t offset = (uint32_t)now - chip;
    int32_t lag;

    if (!chip)
        return;
    if (!m->lags++) {
        m->lag_base = offset;
        m->lag_least = m->lag_most = 0;
        m->lag_sum = 0;
    }
    lag = (int32_t)(offset - m->lag_base);
    if (lag < m->lag_least)
        m->lag_least = lag;
    if (lag > m->lag_most)
        m->lag_most = lag;
    m->lag_sum += lag;
}
int aic_meter_frame(aic_meter *m, const uint8_t *data, size_t length,
                    uint64_t now)
{
    const uint8_t *frame = data + AIC_RX_DESCRIPTOR;
    aic_meter_values *n = &m->now;
    uint32_t bytes, sequence, chip;
    uint8_t tid = 0;
    int first = 0;

    if (length < AIC_RX_DESCRIPTOR + HEADER + 2)
        return 0;
    bytes = (uint32_t)(length - AIC_RX_DESCRIPTOR);
    chip = get32(data + 4);
    sequence = (uint32_t)(frame[22] | frame[23] << 8) >> 4;
    if (!m->start)
        m->start = m->last = now;
    n->frames++;
    n->bytes += bytes;
    m->in_transfer += (uint32_t)length;
    if (frame[1] & 0x08)
        n->retried++;
    if (data[48] & AMSDU)
        n->amsdu++;
    count_vector(m, data + AIC_RECEIVE_VECTOR_OFFSET, bytes);
    count_row(m, data);
    follow_row(m, data, chip, bytes, frame[1] & 0x08, now);
    if (frame[0] & 0x80) {
        tid = frame[24] & 7;
        count_sequence(m, sequence, tid);
    }
    count_lag(m, chip, now);
    if (data[48] & AGREED) {
        n->agreed++;
        first = !(m->agreements & 1u << tid);
        m->agreements |= (uint8_t)(1u << tid);
    }
    if (n->frames > FIRST_SAMPLE && n->samples < AIC_METER_SAMPLES) {
        n->sample_row[n->samples] = data[3];
        n->sample_sequence[n->samples] = sequence;
        n->sample_us[n->samples++] = chip;
    }
    return first ? tid + 1 : 0;
}
int aic_meter_transfer(aic_meter *m, uint64_t now, aic_meter_values *values)
{
    aic_meter_values *n = &m->now;
    const uint32_t bytes = m->in_transfer;
    uint32_t gap;

    m->in_transfer = 0;
    if (!m->start)
        return 0;
    gap = now > m->last ? (uint32_t)(now - m->last) : 0;
    /* After a pause of this length nothing was going on. */
    if (gap < AIC_METER_US) {
        if (gap > n->longest_gap_us)
            n->longest_gap_us = gap;
        if (gap > AIC_METER_GAP_US) {
            n->gaps++;
            n->gap_us += gap;
        }
        m->last = now;
    }
    n->transfers++;
    if (bytes > n->largest_transfer)
        n->largest_transfer = bytes;
    if (now - m->start < AIC_METER_US)
        return 0;
    end_row(m);
    n->us = (uint32_t)(m->last - m->start);
    n->air_us = (uint32_t)(m->air_ns / 1000);
    if (m->lags) {
        n->lag_average_us =
            (uint32_t)(m->lag_sum / (long long)m->lags - m->lag_least);
        n->lag_most_us = (uint32_t)(m->lag_most - m->lag_least);
    }
    *values = *n;
    memset(n, 0, sizeof(*n));
    m->air_ns = 0;
    m->lags = 0;
    /* The next one begins with its first frame if this one ended in a pause. */
    m->start = m->last == now ? now : 0;
    return 1;
}
