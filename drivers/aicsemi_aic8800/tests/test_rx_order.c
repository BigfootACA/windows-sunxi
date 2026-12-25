/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The order in which core/aic_rx.c delivers what an access point sends over a
 * lossy channel. With AIC_VENDOR_ORDER the same frames also go through the
 * reordering of the vendor's Linux driver, which test_rx_order.sh takes from
 * its source, and the results are compared after each frame.
 */
#include "../core/aic_rx.h"
#include "../wifi/meter.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SLOTS = 70, SLOT_SIZE = 256, LOG = 400000, SIZE = 128 };

static const uint8_t ap[6] = {0x02, 0xaa, 0, 0, 0, 1};
static const uint8_t me[6] = {0x02, 0xbb, 0, 0, 0, 2};

static uint32_t now, random_state;
static unsigned out[LOG], outs; /* what our engine delivered */
static unsigned vendor_behind;  /* what the vendor delivers out of order */

static uint32_t rnd(uint32_t n)
{
    random_state = random_state * 1103515245 + 12345;
    return (random_state >> 16) % n;
}

/* ---- The vendor's code and the little of the kernel it uses ---- */

#ifdef AIC_VENDOR_ORDER
typedef uint8_t u8;
typedef uint16_t u16;
#define LINUX_VERSION_CODE 0x60100
#define KERNEL_VERSION(a, b, c) ((a) << 16 | (b) << 8 | (c))
#define bool _Bool
#define true 1
#define false 0
#define ETH_ALEN 6
#define ETH_P_PAE 0x888e
#define NL80211_IFTYPE_STATION 2
#define NL80211_IFTYPE_AP 3
#define NL80211_IFTYPE_P2P_CLIENT 8
#define NL80211_IFTYPE_P2P_GO 9
#define printk(...) ((void)0)
#define txrx_err(...) ((void)0)
#define AICWFDBG(...) ((void)0)
#define ntohs(x) ((u16)((x) << 8 | (x) >> 8))
#define container_of(p, type, member)                                         \
    ((type *)((char *)(p) - offsetof(type, member)))
#define list_entry container_of
#define list_for_each_entry(p, head, member)                                  \
    for (p = container_of((head)->next, __typeof__(*p), member);              \
         &p->member != (head);                                                \
         p = container_of(p->member.next, __typeof__(*p), member))
#define spin_lock_bh(lock) ((void)(lock))
#define spin_unlock_bh(lock) ((void)(lock))
#define jiffies now
#define msecs_to_jiffies(ms) ((uint32_t)(ms))

struct list_head { struct list_head *next, *prev; };
struct work_struct { int unused; };
struct timer_list { int pending; uint32_t expires; };
struct ethhdr { u8 h_dest[6], h_source[6]; u16 h_proto; };
struct sk_buff { u8 *data; unsigned len; };
struct rwnx_vif { struct { int iftype; } wdev; };
struct aicwf_rx_priv {
    void *rwnx_vif;
    int stas_reord_lock, freeq_lock;
    struct list_head stas_reord_list, rxframes_freequeue;
};
struct reord_ctrl {
    struct aicwf_rx_priv *rx_priv;
    u8 enable;
    u16 ind_sn;
    u8 wsize_b;
    int reord_list_lock;
    struct list_head reord_list;
    struct timer_list reord_timer;
    struct work_struct reord_timer_work;
};
struct reord_ctrl_info {
    u8 mac_addr[6];
    struct reord_ctrl preorder_ctrl[8];
    struct list_head list;
};
struct recv_msdu {
    struct sk_buff *pkt;
    u8 tid, forward, is_amsdu;
    u16 seq_num;
    unsigned len;
    u8 *rx_data;
    struct list_head reord_pending_list, rxframe_list;
    struct reord_ctrl *preorder_ctrl;
};

static unsigned vendor_out[LOG], vendor_outs;

static void INIT_LIST_HEAD(struct list_head *l) { l->next = l->prev = l; }
static int list_empty(const struct list_head *l) { return l->next == l; }
static void list_add_tail(struct list_head *n, struct list_head *head)
{
    n->prev = head->prev;
    n->next = head;
    head->prev->next = n;
    head->prev = n;
}
static void list_del_init(struct list_head *n)
{
    n->prev->next = n->next;
    n->next->prev = n->prev;
    INIT_LIST_HEAD(n);
}
static int timer_pending(const struct timer_list *t) { return t->pending; }
static int mod_timer(struct timer_list *t, uint32_t expires)
{
    t->pending = 1;
    t->expires = expires;
    return 0;
}
static int del_timer(struct timer_list *t)
{
    t->pending = 0;
    return 0;
}
static void dev_kfree_skb(struct sk_buff *skb)
{
    free(skb->data);
    free(skb);
}
/* A frame comes from calloc() here and not from a list. */
static void reord_rxframe_free(int *lock, struct list_head *list,
                               struct list_head *frame)
{
    (void)lock;
    (void)list;
    free(container_of(frame, struct recv_msdu, rxframe_list));
}
static struct recv_msdu *reord_rxframe_alloc(int *lock, struct list_head *list)
{
    (void)lock;
    (void)list;
    return calloc(1, sizeof(struct recv_msdu));
}
static int reord_single_frame_ind(struct aicwf_rx_priv *rx_priv,
                                  struct recv_msdu *frame)
{
    assert(vendor_outs < LOG);
    vendor_out[vendor_outs++] = frame->seq_num;
    dev_kfree_skb(frame->pkt);
    reord_rxframe_free(&rx_priv->freeq_lock, NULL, &frame->rxframe_list);
    return 0;
}
static struct reord_ctrl_info station;
static struct reord_ctrl_info *reord_init_sta(struct aicwf_rx_priv *rx_priv,
                                              const u8 *mac)
{
    memset(&station, 0, sizeof(station));
    memcpy(station.mac_addr, mac, 6);
    for (int i = 0; i < 8; i++) {
        struct reord_ctrl *c = &station.preorder_ctrl[i];

        c->enable = true;
        c->ind_sn = 0xffff;
        c->wsize_b = AICWF_REORDER_WINSIZE;
        c->rx_priv = rx_priv;
        INIT_LIST_HEAD(&c->reord_list);
    }
    return &station;
}
int reord_need_check(struct reord_ctrl *preorder_ctrl, u16 seq_num);
static int reorder_timeout = REORDER_UPDATE_TIME;
#include AIC_VENDOR_ORDER

static struct rwnx_vif vif = {{NL80211_IFTYPE_STATION}};
static struct aicwf_rx_priv vendor;

static void vendor_init(void)
{
    memset(&vendor, 0, sizeof(vendor));
    vendor.rwnx_vif = &vif;
    INIT_LIST_HEAD(&vendor.stas_reord_list);
    vendor_outs = vendor_behind = 0;
}
static void vendor_frame(unsigned sequence)
{
    struct sk_buff *skb = calloc(1, sizeof(*skb));
    struct reord_ctrl *c = &station.preorder_ctrl[0];
    const int behind = !list_empty(&vendor.stas_reord_list) &&
                       SN_LESS(sequence, c->ind_sn);
    const unsigned before = vendor_outs;

    skb->data = calloc(1, 64);
    skb->len = 64;
    memcpy(skb->data, me, 6);
#if AIC_VENDOR_ARGUMENTS == 7
    reord_process_unit(reord_rxframe_alloc(NULL, NULL), &vendor, skb,
                       (u16)sequence, 0, 1, 0);
#elif AIC_VENDOR_ARGUMENTS == 6
    reord_process_unit(&vendor, skb, (u16)sequence, 0, 1, 0);
#else
    reord_process_unit(&vendor, skb, (u16)sequence, 0, 1);
#endif
    /* It hands up what comes behind the window; we do not. */
    if (behind) {
        assert(vendor_outs == before + 1);
        vendor_outs = before;
        vendor_behind++;
    }
}
static void vendor_clock(void)
{
    struct reord_ctrl *c = &station.preorder_ctrl[0];

    if (list_empty(&vendor.stas_reord_list) || !c->reord_timer.pending ||
        (int32_t)(now - c->reord_timer.expires) < 0)
        return;
    c->reord_timer.pending = 0;
    reord_timeout_worker(&c->reord_timer_work);
}
static void vendor_end(void)
{
    struct reord_ctrl *c = &station.preorder_ctrl[0];

    while (!list_empty(&c->reord_list)) {
        struct recv_msdu *m = container_of(c->reord_list.next,
                                           struct recv_msdu,
                                           reord_pending_list);

        list_del_init(&m->reord_pending_list);
        dev_kfree_skb(m->pkt);
        free(m);
    }
}
static void compare(void)
{
    static unsigned same;

    if (same > outs)
        same = 0;
    assert(outs == vendor_outs);
    assert(!memcmp(out + same, vendor_out + same,
                   (outs - same) * sizeof(*out)));
    same = outs;
}
#else
static void vendor_init(void) {}
static void vendor_frame(unsigned sequence) { (void)sequence; }
static void vendor_clock(void) {}
static void vendor_end(void) {}
static void compare(void) {}
#endif

/* ---- Our engine and the receive statistics ---- */

static aic_rx rx;
static aic_rx_peer peer;
static aic_rx_slot slots[SLOTS];
static uint8_t buffers[SLOTS * SLOT_SIZE];
static aic_meter meter;
static unsigned sent;

static void on_msdu(void *context, const aic_rx_msdu *m)
{
    (void)context;
    assert(outs < LOG);
    out[outs++] = m->payload[8] | (unsigned)m->payload[9] << 8;
}

static void begin(void)
{
    aic_rx_config config = {
        .peers = &peer, .peer_count = 1, .slots = slots, .slot_count = SLOTS,
        .buffers = buffers, .slot_size = SLOT_SIZE, .msdu = on_msdu};

    assert(aic_rx_init(&rx, &config));
    assert(aic_rx_peer_add(&rx, 1, 0, 0, me, ap));
    assert(aic_rx_set_port(&rx, 1, 1));
    aic_meter_reset(&meter);
    vendor_init();
    outs = sent = 0;
    compare();
    now = 0xffffff80; /* wraps soon */
}

/* place: number in the A-MPDU | A-MPDU << 6. */
static aic_rx_reason arrive(unsigned sequence, unsigned place)
{
    uint8_t p[SIZE] = {0}, *f = p + AIC_RX_DESCRIPTOR;
    const size_t length = 26 + 8 + 2; /* header, LLC and the number */

    sequence &= 4095;
    p[0] = (uint8_t)length;
    p[3] = (uint8_t)place;
    p[48] = 0x60;
    p[50] = 1;
    p[51] = 0xff;
    f[0] = 0x88;
    f[1] = 2;
    memcpy(f + 4, me, 6);
    memcpy(f + 10, ap, 6);
    memcpy(f + 16, ap, 6);
    f[22] = (uint8_t)(sequence << 4);
    f[23] = (uint8_t)(sequence >> 4);
    memcpy(f + 26, "\xaa\xaa\x03\0\0\0\x08\0", 8);
    f[34] = (uint8_t)sequence;
    f[35] = (uint8_t)(sequence >> 8);
    sent++;
    aic_meter_frame(&meter, p, AIC_RX_DESCRIPTOR + length, 1);
    vendor_frame(sequence);
    return aic_rx_frame(&rx, p, AIC_RX_DESCRIPTOR + length, now);
}

/* Every frame has one of these results, and the causes add up. */
static void check_counts(void)
{
    uint32_t sum = 0, waited = 0, came = 0;

    for (int i = 0; i < AIC_RX_CAUSES; i++)
        sum += rx.order.skipped[i];
    assert(sum == rx.count[AIC_RX_GAPS]);
    for (int i = 0; i < AIC_RX_TIMES; i++) {
        waited += rx.order.waited[i];
        came += rx.order.late[i];
    }
    assert(waited <= outs && came <= rx.count[AIC_RX_OLD]);
    assert(outs == rx.count[AIC_RX_MSDUS]);
    assert(outs + rx.count[AIC_RX_OLD] + rx.count[AIC_RX_DUPLICATE] +
               peer.tid[0].stored == sent);
}

static void tick(uint32_t ms)
{
    while (ms--) {
        now++;
        aic_rx_poll(&rx, now);
        vendor_clock();
    }
}

/*
 * An access point that sends rows of frames, first those of which the block
 * ack said that they were lost. loss and drop in 1/1000; drop: it does not
 * send the frame again. exact: compare after each frame.
 */
static void traffic(unsigned rows, unsigned row, unsigned loss, unsigned drop,
                    uint32_t ms, int exact)
{
    unsigned waiting[64], count = 0, next = 4000, group = 0;

    assert(arrive(next++, 0) == AIC_RX_OK);
    while (rows--) {
        unsigned again[64], left = 0;
        const unsigned base = count ? waiting[0] : next;

        while (count < row && next < base + 64)
            waiting[count++] = next++;
        group = (group + 1) & 3;
        for (unsigned i = 0; i < count; i++) {
            if (rnd(1000) < loss) {
                if (rnd(1000) >= drop)
                    again[left++] = waiting[i];
                continue;
            }
            arrive(waiting[i], i | group << 6);
            if (exact)
                compare();
        }
        memcpy(waiting, again, left * sizeof(*again));
        count = left;
        if (ms)
            tick(ms);
        else
            aic_rx_poll(&rx, now);
    }
    check_counts();
}

/* ---- Tests ---- */

/* The pattern of the board: many frames late on the way in, none lost. */
static void test_retransmission(void)
{
    unsigned frames = 0, late = 0, skipped = 0;

    for (unsigned seed = 1; seed <= 40; seed++) {
        random_state = seed;
        begin();
        traffic(300, seed % 2 ? 32 : 7, 10 + seed, 0, 0, 1);
        assert(meter.now.out_of_order);
        assert(meter.now.holes - meter.now.out_of_order < 64);
        assert(!rx.count[AIC_RX_OLD] && !rx.count[AIC_RX_GAPS]);
        for (unsigned i = 0; i < outs; i++)
            assert(out[i] == ((4000 + i) & 4095));
        frames += sent;
        late += meter.now.out_of_order;
        skipped += meter.now.holes;
        vendor_end();
    }
    printf("  sent again: %u frames, late %u, skipped %u, dropped 0\n",
           frames, late, skipped);
}

/* Frames that never come: the window moves past them. */
static void test_loss(void)
{
    unsigned given_up = 0;

    for (unsigned seed = 1; seed <= 40; seed++) {
        random_state = seed;
        begin();
        traffic(300, 32, 10 + seed, 500, 0, 1);
        assert(rx.order.skipped[AIC_RX_BY_WINDOW] == rx.count[AIC_RX_GAPS]);
        assert(!rx.count[AIC_RX_OLD] && !rx.count[AIC_RX_TIMEOUTS]);
        given_up += rx.count[AIC_RX_GAPS];
        vendor_end();
    }
    assert(given_up > 1000);
    printf("  lost for good: %u, all given up by the window\n", given_up);
}

/* One gap at a time that closes before, at or after the time limit. */
static void test_timeout(void)
{
    unsigned came = 0;

    begin();
    random_state = 7;
    arrive(10, 0);
    for (unsigned s = 11; s < 4000; s += 5) {
        const uint32_t wait = rnd(110);

        for (unsigned i = 1; i < 5; i++)
            arrive(s + i, 0);
        compare();
        for (uint32_t i = 0; i < wait; i++) {
            tick(1);
            compare();
        }
        assert(arrive(s, 0) == (wait < AIC_RX_REORDER_MS ? AIC_RX_OK
                                                         : AIC_RX_OLD));
        compare();
        came += wait >= AIC_RX_REORDER_MS;
    }
    check_counts();
    assert(came && rx.count[AIC_RX_OLD] == came);
    assert(rx.order.skipped[AIC_RX_BY_TIMEOUT] == came);
    assert(rx.order.late[0] + rx.order.late[1] + rx.order.late[2] +
               rx.order.late[3] + rx.order.late[4] == came);
    assert(rx.order.late_most > 40 && rx.order.late_most < 60);
    assert(rx.order.waited_most == AIC_RX_REORDER_MS);
#ifdef AIC_VENDOR_ORDER
    assert(vendor_behind == came);
#endif
    vendor_end();
}

/* The bus stops while a frame is missing, and brings it afterwards. */
static void test_pause(void)
{
    /* Nobody looks before the transfer is through: nothing is given up. */
    begin();
    arrive(10, 0);
    arrive(12, 0);
    assert(aic_rx_poll(&rx, now) == AIC_RX_REORDER_MS);
    now += 300;
    arrive(13, 0);
    arrive(11, 0);
    assert(aic_rx_poll(&rx, now) == AIC_RX_IDLE);
    assert(outs == 4 && !rx.count[AIC_RX_GAPS] && !rx.count[AIC_RX_OLD]);
    assert(rx.order.waited_most == 300 && rx.order.waited[5] == 1);
    vendor_end();
    /* The timer runs in the pause: 11 is given up, as the vendor does. */
    begin();
    arrive(10, 0);
    arrive(12, 0);
    tick(300);
    compare();
    assert(outs == 2 && rx.order.skipped[AIC_RX_BY_TIMEOUT] == 1);
    assert(arrive(11, 0) == AIC_RX_OLD && rx.order.late[5] == 1);
    assert(rx.order.late_most == 250);
    /* Only once, although it comes again. */
    assert(arrive(11, 0) == AIC_RX_OLD && rx.order.late[5] == 1);
    vendor_end();
}

/* The other causes, and what must not count as late. */
static void test_causes(void)
{
    begin();
    arrive(10, 0);
    arrive(12, 0);
    assert(aic_rx_bar(&rx, 1, 0, 12, now));
    assert(rx.order.skipped[AIC_RX_BY_REQUEST] == 1 && outs == 2);
    arrive(14, 0);
    assert(aic_rx_flush(&rx, 1, now));
    assert(rx.order.skipped[AIC_RX_BY_FLUSH] == 1 && outs == 3);
    /* 12 was delivered, 13 was not; a repeat of 12 is not late. */
    assert(arrive(12, 0) == AIC_RX_OLD && !rx.order.late[0]);
    assert(arrive(13, 0) == AIC_RX_OLD && rx.order.late[0] == 1);
    /* A jump over more than a window, from 15 to 937. */
    arrive(1000, 0);
    assert(rx.order.skipped[AIC_RX_BY_WINDOW] == 922);
    assert(arrive(936, 0) == AIC_RX_OLD && rx.order.late[0] == 2);
    assert(arrive(873, 0) == AIC_RX_OLD && rx.order.late[0] == 3);
    /* More than a window behind: its place has another number now. */
    assert(arrive(871, 0) == AIC_RX_OLD && rx.order.late[0] == 3);
    assert(rx.count[AIC_RX_GAPS] == 924);
    vendor_end();
    /* 75 has the place of 11, which was given up, but it was delivered. */
    begin();
    arrive(10, 0);
    arrive(12, 0);
    tick(AIC_RX_REORDER_MS);
    for (unsigned i = 13; i < 76; i++)
        assert(arrive(i, 0) == AIC_RX_OK);
    assert(arrive(75, 0) == AIC_RX_OLD && !rx.order.late[0]);
    vendor_end();
    /* No memory: 11 is given up for 14. */
    begin();
    rx.config.slot_count = 1;
    arrive(10, 0);
    arrive(12, 0);
    assert(arrive(14, 0) == AIC_RX_OK && outs == 2);
    assert(rx.order.skipped[AIC_RX_BY_BUFFER] == 1);
    check_counts();
    vendor_end();
}

/* Heavy loss with the clock running: how many come after they were given up. */
static void test_busy(void)
{
    uint32_t ours = 0, timeouts = 0;
    unsigned frames = 0, theirs = 0;

    for (unsigned seed = 1; seed <= 40; seed++) {
        random_state = seed;
        begin();
        traffic(400, 24, 300, 0, 4, 0);
        ours += rx.count[AIC_RX_OLD];
        timeouts += rx.count[AIC_RX_TIMEOUTS];
        theirs += vendor_behind; /* none without its code */
        frames += sent;
        vendor_end();
    }
    printf("  loss of 30 %%: %u frames, %u timeouts, too late %u", frames,
           (unsigned)timeouts, (unsigned)ours);
#ifdef AIC_VENDOR_ORDER
    printf(", vendor %u", theirs);
    assert(ours <= theirs);
#endif
    (void)theirs;
    puts("");
}

int main(void)
{
    test_retransmission();
    test_loss();
    test_timeout();
    test_pause();
    test_causes();
    test_busy();
#ifdef AIC_VENDOR_ORDER
    puts("receive order, same as " AIC_VENDOR_NAME ": ok");
#else
    puts("receive order: ok");
#endif
    return 0;
}
