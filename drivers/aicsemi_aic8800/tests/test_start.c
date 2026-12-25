/* SPDX-License-Identifier: GPL-2.0-only */
/* Host test of chip/aic_start.c. usage: test_start [package-directory] */
#include "test_start.h"
#include "../chip/aic_load.h"
#include "../chip/aic_start.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
#define CHECK(condition)                                                 \
    do {                                                                 \
        checks++;                                                        \
        if (!(condition)) {                                              \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__,           \
                    #condition);                                         \
            exit(1);                                                     \
        }                                                                \
    } while (0)

enum { MESSAGES = 16 };
typedef struct {
    aic_start_message head;
    uint8_t payload[AIC_REQUEST_MAX];
} message;

/* All messages of one chip; the count is the return value. */
static int collect(message *list, uint8_t chip, int h_variant, int running)
{
    int count = 0, result;

    do {
        message *m = &list[count];

        CHECK(count < MESSAGES);
        memset(m, 0xa5, sizeof(*m));
        result = running ? aic_start_running(chip, (unsigned)count, &m->head,
                                             m->payload, sizeof(m->payload))
                         : aic_start_radio(chip, h_variant, (unsigned)count,
                                           &m->head, m->payload,
                                           sizeof(m->payload));
        CHECK(result == 0 || result == 1);
        if (result) {
            CHECK(m->head.length && m->head.length <= AIC_REQUEST_MAX);
            CHECK(m->head.confirm == m->head.id + 1);
            count++;
        }
    } while (result);
    return count;
}

/* No buffer that is too short is written past its end or taken as enough. */
static void test_capacity(uint8_t chip, int running, int count,
                          const message *list)
{
    for (int i = 0; i < count; i++) {
        for (size_t capacity = 0; capacity <= AIC_REQUEST_MAX; capacity++) {
            uint8_t *out = malloc(capacity + !capacity);
            aic_start_message head;
            int result;

            CHECK(out);
            result = running ? aic_start_running(chip, (unsigned)i, &head,
                                                 out, capacity)
                             : aic_start_radio(chip, 0, (unsigned)i, &head,
                                               out, capacity);
            CHECK(result == (capacity >= list[i].head.length ? 1 : -1));
            if (result == 1)
                CHECK(head.length == list[i].head.length &&
                      memcmp(out, list[i].payload, head.length) == 0);
            free(out);
        }
    }
}

static void test_shape(void)
{
    static const struct { int radio, running, power, calibration; } want[] = {
        [AIC_CHIP_8800] = { 2, 0, 10, 24 },
        [AIC_CHIP_DCDW] = { 6, 1, 95, 24 },
        [AIC_CHIP_DLN] = { 2, 0, 95, 24 },
        [AIC_CHIP_D80] = { 2, 0, 95, 24 },
        [AIC_CHIP_D80N] = { 2, 0, 95, 24 },
        [AIC_CHIP_D80X2] = { 2, 0, 95, 576 },
    };
    static message list[MESSAGES], other[MESSAGES];
    aic_start_message head;
    uint8_t out[AIC_REQUEST_MAX];

    for (uint8_t chip = 0; chip < AIC_CHIP_COUNT; chip++) {
        int count = collect(list, chip, 0, 0);

        CHECK(count == want[chip].radio);
        CHECK(list[0].head.id == AIC_MM_SET_TXPWR_LVL_REQ &&
              list[0].head.length == want[chip].power);
        CHECK(list[count - 1].head.id == AIC_MM_SET_RF_CALIB_REQ &&
              list[count - 1].head.length == want[chip].calibration);
        test_capacity(chip, 0, count, list);
        /* Only the transmit gain of the DC and DW depends on the variant. */
        CHECK(collect(other, chip, 1, 0) == count);
        for (int i = 0; i < count; i++)
            CHECK((memcmp(&list[i], &other[i], sizeof(message)) != 0) ==
                  (chip == AIC_CHIP_DCDW && (i == 1 || i == 2)));
        count = collect(list, chip, 0, 1);
        CHECK(count == want[chip].running);
        test_capacity(chip, 1, count, list);
        CHECK(aic_start_radio(chip, 0, ~0u, &head, out, sizeof(out)) == 0);
        CHECK(aic_start_running(chip, ~0u, &head, out, sizeof(out)) == 0);
        CHECK(aic_start_radio(chip, 0, 0, NULL, out, sizeof(out)) == -1);
        CHECK(aic_start_radio(chip, 0, 0, &head, NULL, sizeof(out)) == -1);
        CHECK(aic_start_running(chip, 0, NULL, out, sizeof(out)) == -1);
        CHECK(aic_start_running(chip, 0, &head, NULL, sizeof(out)) == -1);
    }
    for (unsigned chip = AIC_CHIP_COUNT; chip < 256; chip++) {
        CHECK(aic_start_radio((uint8_t)chip, 0, 0, &head, out,
                              sizeof(out)) == -1);
        CHECK(aic_start_running((uint8_t)chip, 0, &head, out,
                                sizeof(out)) == -1);
    }
}


#ifdef AIC_VENDOR_SOURCE
static message theirs[MESSAGES];
static int their_count;
static const char *package;

void sent(uint16_t id, uint16_t destination, uint16_t confirm,
          const void *payload, size_t length)
{
    message *m = &theirs[their_count++];

    CHECK(their_count <= MESSAGES && length <= sizeof(m->payload));
    CHECK(destination == id >> 10);
    m->head.id = id;
    m->head.confirm = confirm;
    m->head.length = (uint16_t)length;
    memcpy(m->payload, payload, length);
}

uint8_t *package_file(const char *name, uint32_t *size)
{
    static const char *const directories[] = {
        "aic8800", "aic8800DC", "aic8800DLN", "aic8800D80", "aic8800D80N",
        "aic8800D80X2"
    };

    for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); i++) {
        char path[512];
        uint8_t *bytes;
        FILE *f;

        CHECK(snprintf(path, sizeof(path), "%s/%s/%s", package,
                       directories[i], name) < (int)sizeof(path));
        f = fopen(path, "rb");
        if (!f)
            continue;
        bytes = malloc(1 << 20);
        CHECK(bytes);
        *size = (uint32_t)fread(bytes, 1, 1 << 20, f);
        fclose(f);
        printf("  read %s, %u bytes\n", name, *size);
        return bytes;
    }
    fprintf(stderr, "%s is not in the package\n", name);
    exit(1);
}

static void compare(const char *name, const char *part, const message *ours,
                    int count)
{
    for (int i = 0; i < count || i < their_count; i++) {
        const message *a = &ours[i], *b = &theirs[i];

        if (i >= count || i >= their_count || a->head.id != b->head.id ||
            a->head.confirm != b->head.confirm ||
            a->head.length != b->head.length) {
            fprintf(stderr, "%s, %s: message %d of %d/%d: ours %u, %u bytes;"
                    " vendor %u, %u bytes\n", name, part, i, count,
                    their_count, a->head.id, a->head.length, b->head.id,
                    b->head.length);
            exit(1);
        }
        for (int k = 0; k < a->head.length; k++) {
            if (a->payload[k] != b->payload[k]) {
                fprintf(stderr, "%s, %s: message %u, byte %d: ours %02x,"
                        " vendor %02x\n", name, part, a->head.id, k,
                        a->payload[k], b->payload[k]);
                exit(1);
            }
            checks++;
        }
    }
    their_count = 0;
}

static void test_vendor(void)
{
    static const struct { const char *name; uint8_t chip; } ics[IC_COUNT] = {
        [IC_8801] = { "8801", AIC_CHIP_8800 },
        [IC_DC] = { "DC", AIC_CHIP_DCDW },
        [IC_DW] = { "DW", AIC_CHIP_DCDW },
        [IC_DLN] = { "DLN", AIC_CHIP_DLN },
        [IC_D80] = { "D80", AIC_CHIP_D80 },
        [IC_D80N] = { "D80N", AIC_CHIP_D80N },
        [IC_D80X2] = { "D80X2", AIC_CHIP_D80X2 },
        [IC_D89X2] = { "D89X2", AIC_CHIP_D80X2 },
    };
    static message ours[MESSAGES];

    for (vendor_ic ic = 0; ic < IC_COUNT; ic++) {
        const uint8_t chip = ics[ic].chip;
        int total = 0;

        printf("%s:\n", ics[ic].name);
        ours[0].head.id = AIC_MM_SET_STACK_START_REQ;
        ours[0].head.confirm = AIC_MM_SET_STACK_START_CFM;
        ours[0].head.length = (uint16_t)aic_put_stack_start(
            ours[0].payload, sizeof(ours[0].payload), 1,
            aic_chip_get(chip)->vendor_info);
        CHECK(vendor_stack_start(ic) == 0 && their_count == 1);
        compare(ics[ic].name, "stack start", ours, 1);
        /* The loader accepts the ROM revisions 1 and 2 of the DC and DW. For
         * revision 0 the vendor sends the power in another form. */
        for (uint8_t sub_id = 1; sub_id <= 2; sub_id++) {
            for (int h = 0; h < 2; h++) {
                CHECK(vendor_radio(ic, h ? 0xc3 : 3, sub_id) == 0);
                total = collect(ours, chip, h, 0);
                compare(ics[ic].name, "radio", ours, total);
            }
        }
        CHECK(vendor_running(ic) == 0);
        compare(ics[ic].name, "running", ours, collect(ours, chip, 0, 1));
        printf("  %d radio messages, as the vendor's\n", total);
    }
}
#endif

int main(int argc, char **argv)
{
    test_shape();
#ifdef AIC_VENDOR_SOURCE
    CHECK(argc == 2);
    package = argv[1];
    test_vendor();
#else
    (void)argc;
    (void)argv;
#endif
    printf("start messages: %d checks passed\n", checks);
    return 0;
}
