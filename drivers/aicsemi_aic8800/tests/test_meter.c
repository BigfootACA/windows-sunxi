/* SPDX-License-Identifier: GPL-2.0-or-later */
#undef NDEBUG
#include "../wifi/meter.h"
#include "../core/aic_rx.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { PAYLOAD = 1474, FRAME = AIC_RX_DESCRIPTOR + 26 + PAYLOAD };
static uint8_t data[FRAME];
static aic_meter meter;
static uint8_t again; /* 0x08: the frames are sent once more */

static void set_he(uint8_t format, uint8_t width, uint8_t mcs)
{
    uint8_t *v = data + AIC_RECEIVE_VECTOR_OFFSET;
    memset(v, 0, AIC_RECEIVE_VECTOR);
    v[0] = (uint8_t)(format | width << 4);
    v[7] = 0x80;
    v[12] = mcs;
}
static int frame(uint8_t row, uint8_t group, uint32_t sequence, uint32_t chip,
                 uint64_t now)
{
    uint8_t *f = data + AIC_RX_DESCRIPTOR;
    data[3] = (uint8_t)(row | group << 6);
    memcpy(data + 4, &chip, 4);
    data[48] = 0x60;
    f[0] = 0x88;
    f[1] = (uint8_t)(0x42 | again);
    f[22] = (uint8_t)(sequence << 4);
    f[23] = (uint8_t)(sequence >> 4);
    f[24] = 0;
    return aic_meter_frame(&meter, data, sizeof(data), now);
}

/* 1000 rows of 8 at 1 ms, two in one transfer; every tenth row loses its third
 * frame, which comes again as the first of the next. */
static void test_rows(void)
{
    aic_meter_values v;
    uint32_t sequence = 4000, lost = 0;
    uint64_t now = 5000000;
    int have = 0, ends = 0;

    aic_meter_reset(&meter);
    set_he(5, AIC_WIDTH_80, 9);
    for (uint32_t i = 0; i < 1010 && !ends; i++) {
        const uint8_t group = i & 3;
        uint8_t row = 0;
        now += 1000;
        if (have) {
            /* Only the last frame of a row says when it came. */
            frame(row++, group, lost, 0, now);
            have = 0;
        }
        for (uint32_t k = 0; k < 8; k++, sequence++) {
            /* The clock of the chip is about to wrap; 300 us, later 900. */
            const uint32_t late = i % 100 ? 300 : 900,
                           chip = (uint32_t)(now - late) - 5100000u;
            const int first = i % 10 == 9 && k == 2;
            if (first) {
                lost = sequence;
                have = 1;
                row++;
                continue;
            }
            assert(frame(row++, group, sequence, k == 7 ? chip : 0, now) ==
                   (!i && !k ? 1 : 0));
        }
        if (i & 1)
            ends = aic_meter_transfer(&meter, now, &v);
    }
    assert(ends);
    assert(v.us >= 1000000 && v.us < 1003000);
    assert(v.frames > 7900 && v.bytes == (uint64_t)v.frames * (26 + PAYLOAD));
    assert(v.format[3] == v.frames && v.width[2] == v.frames &&
           v.mcs[9] == v.frames && v.short_guard == v.frames &&
           v.ldpc == v.frames && v.agreed == v.frames);
    assert(!v.amsdu && !v.retried && !v.two_streams);
    assert(v.rows > 990 && v.rows < 1010 && v.longest_row == 9);
    assert(v.lost_in_rows >= 99 && v.lost_in_rows <= 101);
    assert(v.size[2] >= v.rows - 101 && v.size[3] >= 99);
    /* 1500 bytes at 480.3 Mbit/s are 25 us. */
    assert(v.air_us / v.frames == 24 && v.air_us > 190000);
    assert(v.holes == v.lost_in_rows && v.out_of_order >= v.holes - 1);
    assert(v.transfers > 495 && v.transfers < 510);
    assert(v.largest_transfer >= 16u * FRAME);
    assert(v.longest_gap_us == 2000 && !v.gaps);
    assert(v.lag_most_us == 600 && v.lag_average_us < 20);
    assert(v.samples == AIC_METER_SAMPLES);
    assert(v.sample_row[0] == (0u | 0u << 6) && v.sample_row[1] == 1);
    /* Eight, the seven of the row with a loss, one. */
    for (int i = 0, times = 0; i < AIC_METER_SAMPLES; i++) {
        times += v.sample_us[i] != 0;
        assert(i < AIC_METER_SAMPLES - 1 || times == 2);
    }
    assert(v.sample_sequence[1] ==
           ((v.sample_sequence[0] + 1) & 4095));
}
/* The numbers differ in each interval; a pause ends one; other formats. */
static void test_pause(void)
{
    aic_meter_values v;
    uint64_t now = 100;

    aic_meter_reset(&meter);
    assert(!aic_meter_transfer(&meter, now, &v));
    memset(data + AIC_RECEIVE_VECTOR_OFFSET, 0, AIC_RECEIVE_VECTOR);
    data[12] = 0x01; /* 802.11a, 6 Mbit/s */
    data[15] = 1;
    data[16] = 0xb0;
    frame(0, 0, 1, 0, now);
    frame(0, 0, 1, 0, now);
    assert(!aic_meter_transfer(&meter, now, &v));
    set_he(6, AIC_WIDTH_80, 4);
    data[12 + 11] = 2 << 5; /* 106 tones */
    now += 10000;
    frame(0, 1, 5, 10000, now);
    assert(!aic_meter_transfer(&meter, now, &v));
    now += 3000000;
    frame(0, 1, 6, 3010000, now);
    assert(aic_meter_transfer(&meter, now, &v));
    assert(v.us == 10000 && v.frames == 4 && v.rows == 4 && v.size[0] == 4);
    assert(v.format[0] == 2 && v.format[4] == 2 && v.mcs[4] == 2);
    assert(v.gaps == 1 && v.gap_us == 10000 && v.longest_gap_us == 10000);
    assert(v.holes == 3 && !v.out_of_order && !v.lag_most_us && !v.samples);
    /* Nothing is left of it, and the next one starts with its first frame. */
    assert(!aic_meter_transfer(&meter, now + 1, &v));
    now += 5000000;
    frame(0, 0, 7, 0, now);
    assert(!aic_meter_transfer(&meter, now + 999999, &v));
    assert(aic_meter_transfer(&meter, now + 1000000, &v));
    assert(v.frames == 1 && v.us == 1000000 && !v.holes);
    /* Too short, and a rate that does not exist. */
    assert(!aic_meter_frame(&meter, data, AIC_RX_DESCRIPTOR + 24, now));
    set_he(15, 7, 15);
    assert(!frame(63, 3, 8, 0, now));
}
/* ---- changes between long and short rows ---- */

static uint32_t chip_clock, row_group;
/* A row of so many; the bits of lost are the numbers that do not arrive. Only
 * the last one carries the time. */
static void send_row(unsigned n, uint64_t lost)
{
    chip_clock += 500;
    row_group = (row_group + 1) & 3;
    for (unsigned i = 0; i < n; i++) {
        if (lost >> i & 1)
            continue;
        meter.in_flight = n;
        frame((uint8_t)i, (uint8_t)row_group, i, i + 1 == n ? chip_clock : 0,
              7000000u + chip_clock);
    }
}
static void send_rows(unsigned count, unsigned n)
{
    while (count--)
        send_row(n, 0);
}
static void test_changes(void)
{
    aic_meter_change c;
    aic_meter_values v;
    uint32_t before;

    aic_meter_reset(&meter);
    set_he(5, AIC_WIDTH_80, 9);
    chip_clock = 0xffffff00u; /* wraps soon */
    /* A new link begins with short rows, which is no change. */
    send_rows(40, 3);
    assert(!aic_meter_take_change(&meter, &c));
    /* One long row is no change either, nor are seven of sixteen. */
    send_row(30, 0);
    send_rows(30, 3);
    for (int i = 0; i < 7; i++) {
        send_row(30, 0);
        send_row(2, 0);
    }
    send_rows(30, 3);
    assert(!aic_meter_take_change(&meter, &c));
    /* Every other one is: told when the sixteenth has ended. */
    before = chip_clock;
    for (int i = 0; i < 8; i++) {
        send_row(30, 0);
        send_row(2, 0);
    }
    assert(!aic_meter_take_change(&meter, &c));
    send_row(17, 0);
    assert(aic_meter_take_change(&meter, &c));
    assert(!aic_meter_take_change(&meter, &c));
    assert(c.number == 1 && c.is_long && c.before == 8);
    assert(c.chip == before + 500 && c.at == 7000000u + before + 500);
    assert(c.us == 15 * 500 && c.frames == 8 * 32 && !c.missing);
    assert(c.bytes == c.frames * (26u + PAYLOAD));
    for (int i = 0; i < 8; i++)
        assert(c.row[i].frames == 3 && c.row[i].gap == 500 &&
               c.row[i].in_flight == 3 && c.row[i].mcs == 9 &&
               c.row[i].rate == 480300 && c.row[i].first_missing == 255);

    /* Rows of 14 to 16 are neither. Twelve that arrive look short when the
     * last eight are lost, but not when others are. */
    for (unsigned i = 0; i < 40; i++)
        send_row(14 + i % 3, 0);
    for (int i = 0; i < 40; i++)
        send_row(20, 0x000ff000);
    assert(aic_meter_take_change(&meter, &c) && !c.is_long && c.number == 2);
    aic_meter_reset(&meter);
    send_rows(17, 40);
    assert(aic_meter_take_change(&meter, &c) && c.is_long && !c.before);
    assert(c.number == 1 && !c.row[0].frames);
    for (int i = 0; i < 40; i++)
        send_row(20, 0x0007fe00);
    assert(!aic_meter_take_change(&meter, &c));

    /* Fifteen short ones are not enough; the end of an interval and a pause
     * do not divide a row. */
    send_rows(15, 7);
    send_row(17, 0x5); /* the first and the third */
    send_rows(1, 7);
    assert(!aic_meter_take_change(&meter, &c));
    aic_meter_transfer(&meter, 7000000u + (uint64_t)chip_clock + 3000000, &v);
    frame(7, (uint8_t)row_group, 8, chip_clock + 7, 7000000u + chip_clock);
    send_rows(15, 7);
    assert(!aic_meter_take_change(&meter, &c));
    send_row(1, 0);
    assert(aic_meter_take_change(&meter, &c));
    assert(c.number == 2 && !c.is_long && c.before == 8);
    assert(c.frames == 16 * 7 + 1);
    assert(c.row[7].frames == 15 && c.row[7].missing == 2 &&
           c.row[7].first_missing == 0 && !c.row[7].retried);
    assert(c.row[6].frames == 7 && !c.row[6].missing);
    assert(c.chip && c.us == 15 * 500 - 7); /* the first ended later */

    /* The last frame of the row before the change and of the first one after it
     * is lost, and the time with it. */
    aic_meter_reset(&meter);
    send_rows(20, 32);
    assert(aic_meter_take_change(&meter, &c) && c.is_long);
    send_rows(3, 32);
    send_row(32, 0x80000000u);
    send_row(7, 0x40);
    send_rows(16, 7);
    assert(aic_meter_take_change(&meter, &c) && !c.is_long);
    assert(!c.chip && !c.us && c.row[6].gap == 500 && c.row[6].chip);
    assert(!c.row[7].chip && !c.row[7].gap && c.row[7].frames == 31);
    aic_meter_reset(&meter);
    send_rows(17, 7);
    send_rows(17, 32);
    assert(aic_meter_take_change(&meter, &c) && c.is_long);
    send_rows(17, 7);
    assert(aic_meter_take_change(&meter, &c) && c.number == 2);

    /* What the AP sends again; 802.11a has no MCS. */
    send_rows(17, 32);
    assert(aic_meter_take_change(&meter, &c) && c.is_long && c.number == 3);
    memset(data + AIC_RECEIVE_VECTOR_OFFSET, 0, AIC_RECEIVE_VECTOR);
    data[12] = 0x01;
    data[15] = 1;
    data[16] = 0xb0;
    again = 0x08;
    send_row(18, 0);
    again = 0;
    send_rows(17, 1);
    assert(aic_meter_take_change(&meter, &c) && !c.is_long);
    assert(c.row[7].mcs == 255 && c.row[7].rate == 6000);
    assert(c.row[6].mcs == 9 && c.row[6].rate == 480300);
    assert(c.row[7].retried == 18 && !c.row[6].retried);
}
static void test_limits(void)
{
    const aic_radio radio = {AIC_WIDTH_80, 1, 11, 1};
    aic_capabilities full, less;

    aic_default_capabilities(&full, AIC_MODE_HT | AIC_MODE_VHT | AIC_MODE_HE,
                             &radio);
    less = full;
    aic_limit_capabilities(&less, 0);
    assert(!memcmp(&less, &full, sizeof(full)));
    aic_limit_capabilities(&less, AIC_WITHOUT_BEAMFORMING);
    assert(less.vht_info == 0x03800131 && less.ht_info == full.ht_info);
    assert(!less.he_phy[4] && !less.he_phy[5] && less.he_phy[6] == 0x80);
    less = full;
    aic_limit_capabilities(&less, AIC_WITHOUT_LONG_AMSDU);
    assert(less.vht_info == (full.vht_info & ~3u) &&
           less.ht_info == (full.ht_info & ~0x800u));
    assert(!memcmp(less.he_phy, full.he_phy, sizeof(full.he_phy)));
}
int main(void)
{
    test_rows();
    test_pause();
    test_changes();
    test_limits();
    puts("PASS: rows and losses in them, sequence, rates, transfers, waiting, pauses; changes between long and short rows; reduced capabilities");
    return 0;
}
