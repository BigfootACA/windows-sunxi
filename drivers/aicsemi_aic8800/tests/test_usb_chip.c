/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AicUsbPrepareChip() of firmware.c on the simulated chips of test_chip.c, with
 * the stand-in for the WDK of test_boot.c. test_boot.sh runs it.
 */
#define BOOT_WITHOUT_MAIN
#define AicUsbRead boot_usb_read
#define AicUsbWrite boot_usb_write
#include "test_boot.c"
#undef AicUsbRead
#undef AicUsbWrite
#include "firmware.h"

NTSTATUS AicUsbRead(AIC_USB *bus, BOOLEAN message, UCHAR *buffer,
                    ULONG capacity, ULONG *received);
NTSTATUS AicUsbWrite(AIC_USB *bus, BOOLEAN message, const UCHAR *frame,
                     ULONG length);

static BOOLEAN answers_on_message; /* the IN pipe that the chip uses */
static int reads, writes, broken;  /* fail this write, from 1 */

/* The other pipe has nothing to say. */
NTSTATUS AicUsbRead(AIC_USB *bus, BOOLEAN message, UCHAR *buffer,
                    ULONG capacity, ULONG *received)
{
    reads++;
    if (bus->MessageIn && message != answers_on_message) {
        clock_100ns += 15000000;
        *received = 0;
        return STATUS_IO_TIMEOUT;
    }
    return boot_usb_read(bus, TRUE, buffer, capacity, received);
}
NTSTATUS AicUsbWrite(AIC_USB *bus, BOOLEAN message, const UCHAR *frame,
                     ULONG length)
{
    if (++writes == broken)
        return STATUS_DEVICE_NOT_READY;
    return boot_usb_write(bus, message, frame, length);
}

static NTSTATUS prepare(const scenario *s, int pipes, AIC_USB_CHIP *chip)
{
    AIC_USB bus = { 0 };
    NTSTATUS status;

    if (pipes)
        bus.MessageIn = &bus;
    now.descriptor.idVendor = s->vendor;
    now.descriptor.idProduct = s->product;
    clock_100ns = 0;
    opened = closed = answers = reads = writes = 0;
    reset_files();
    answer_size = 0;
    late = 0;
    setup(s);
    memset(chip, 0xa5, sizeof(*chip));
    status = AicUsbPrepareChip(&bus, &bus, chip);
    CHECK(opened == closed && blocks == 0);
    return status;
}

int main(void)
{
    static change expected[TRACE_MAX];
    static aic_loader l;
    const setting usual = { .descriptor = { .bcdUSB = 0x0200 } };
    AIC_USB_CHIP chip;
    int loaded = 0, untouched = 0, refused = 0;

    make_files();
    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        const scenario *s = &scenarios[i];
        const aic_device_id *id = aic_device_find(AIC_BUS_USB, s->vendor,
                                                  s->product);
        platform p = normal;
        ULONGLONG usual_time = 0;
        int count, commands;

        now = usual;
        if (id->stage == AIC_STAGE_BOOT) {
            CHECK(prepare(s, 1, &chip) == STATUS_NOT_SUPPORTED);
            CHECK(!changes && !reads && !writes && !opened);
            refused++;
            continue;
        }
        if (id->stage == AIC_STAGE_RUNNING && id->chip != AIC_CHIP_8800) {
            CHECK(prepare(s, 1, &chip) == 0 && chip.Id == id);
            CHECK(!chip.Revision && !chip.HVariant);
            CHECK(!changes && !reads && !writes && !opened);
            untouched++;
            continue;
        }
        /* The loader alone, which test_chip.c compares with the vendor's. */
        setup(s);
        CHECK(run(s, &p, &l) == s->expected);
        count = changes;
        memcpy(expected, trace, sizeof(expected));
        /* One IN pipe, then two, with the answers on either; then other
         * messages in between, and one message per transfer. */
        commands = 0;
        for (int variant = 0; variant < 5; variant++) {
            NTSTATUS status;

            answers_on_message = variant != 2;
            now = usual;
            now.noise = variant >= 3;
            now.split = variant == 4;
            status = prepare(s, variant != 0, &chip);
            CHECK((status == 0) == (s->expected == AIC_LOAD_OK));
            CHECK(chip.Id == id && chip.Revision == l.chip_id &&
                  chip.HVariant == l.h_variant);
            CHECK(changes == count &&
                  memcmp(trace, expected, sizeof(change) * (size_t)count) == 0);
            if (!variant) {
                usual_time = clock_100ns;
                commands = writes;
            }
            CHECK(writes == commands);
            /* The wrong pipe is tried once, not for every message. */
            CHECK(clock_100ns == usual_time + (variant == 2 ? 15000000 : 0));
        }
        answers_on_message = TRUE;
        for (int k = 1; k <= p.images; k++) {
            now = usual;
            now.missing = k;
            CHECK(prepare(s, 1, &chip) == STATUS_OBJECT_NAME_NOT_FOUND);
            now = usual;
            now.corrupt = k;
            CHECK(prepare(s, 1, &chip) == STATUS_INVALID_IMAGE_HASH);
        }
        /* The bus fails at each message in turn. */
        now = usual;
        for (int k = 1; k <= commands; k++) {
            broken = k;
            CHECK(prepare(s, 1, &chip) == STATUS_DEVICE_NOT_READY);
            CHECK(writes == k);
        }
        broken = 0;
        /* The chip stops answering: one wait of 4.5 s, not one per message. */
        if (commands > 1) {
            now.silent = commands / 2;
            CHECK(prepare(s, 1, &chip) == STATUS_IO_TIMEOUT);
            CHECK(clock_100ns <= usual_time + 60000000);
        }
        loaded++;
    }
    CHECK(loaded && untouched && refused);
    {
        const scenario unknown = { .name = "unknown", .vendor = 0xa69c,
                                   .product = 0x1234 };

        now = usual;
        CHECK(prepare(&unknown, 1, &chip) == STATUS_NOT_SUPPORTED);
        CHECK(!chip.Id && !writes && !reads);
    }
    for (int i = 0; i < AIC_FIRMWARE_COUNT; i++)
        free(files[i].bytes);
    printf("chips of the Wi-Fi driver: %d cases loaded, %d left alone, %d"
           " refused; %d checks passed\n", loaded, untouched, refused, checks);
    return 0;
}
