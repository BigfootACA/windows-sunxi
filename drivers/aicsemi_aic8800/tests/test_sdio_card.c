/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../bus/sdio_kmdf.c"
#include <stdio.h>

static long checks;
#define CHECK(x) do { checks++; if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

/* The bus driver and a card of one function. */
static struct {
    SDBUS_INTERFACE_PARAMETERS parameters;
    int references, allocated, mdls, requests, commands, acknowledged;
    int fail_at;            /* request number, or -1 */
    NTSTATUS failure;
    int fail_allocation;    /* 1: the next one */
    int bad_response, short_transfer;
    BOOLEAN enabled, asserted, masked;
    USHORT block;
    UCHAR function, registers[8][32], fifo[512 * 511];
} bus;
static AIC_CARD *card;
static int interrupts, gone, acknowledge_at_once;
static NTSTATUS gone_status;

void ExInitializeRundownProtection(EX_RUNDOWN_REF *r) { r->down = r->users = 0; }
void ExReInitializeRundownProtection(EX_RUNDOWN_REF *r)
{
    CHECK(r->down && !r->users);
    r->down = 0;
}
BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *r)
{
    if (r->down)
        return FALSE;
    r->users++;
    return TRUE;
}
void ExReleaseRundownProtection(EX_RUNDOWN_REF *r) { CHECK(r->users-- > 0); }
void ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r)
{
    CHECK(!r->users); /* otherwise this thread would wait for itself */
    r->down = 1;
}
void *ExAllocatePool2(int flags, size_t size, ULONG tag)
{
    (void)tag;
    CHECK(flags == POOL_FLAG_NON_PAGED);
    if (bus.fail_allocation && !--bus.fail_allocation)
        return NULL;
    bus.allocated++;
    return calloc(1, size);
}
void ExFreePoolWithTag(void *p, ULONG tag) { (void)tag; bus.allocated--; free(p); }
PMDL IoAllocateMdl(void *data, ULONG length, int secondary, int quota, void *irp)
{
    PMDL mdl;

    CHECK(!secondary && !quota && !irp);
    if (bus.fail_allocation && !--bus.fail_allocation)
        return NULL;
    mdl = calloc(1, sizeof(*mdl));
    mdl->data = data;
    mdl->length = length;
    bus.mdls++;
    return mdl;
}
void MmBuildMdlForNonPagedPool(PMDL mdl) { mdl->built = 1; }
void IoFreeMdl(PMDL mdl) { bus.mdls--; free(mdl); }

static void bus_reference(void *c) { CHECK(c == &bus); bus.references++; }
static void bus_dereference(void *c)
{
    CHECK(c == &bus && !bus.enabled);
    bus.references--;
    bus.parameters.CallbackRoutine = NULL;
}
static void bus_interrupt(void)
{
    while (bus.parameters.CallbackRoutine && bus.enabled && bus.asserted &&
           !bus.masked) {
        bus.masked = TRUE;
        bus.parameters.CallbackRoutine(bus.parameters.CallbackRoutineContext,
                                       SDBUS_INTTYPE_DEVICE);
    }
}
static NTSTATUS bus_acknowledge(void *c)
{
    CHECK(c == &bus && bus.masked);
    bus.masked = FALSE;
    bus.acknowledged++;
    return STATUS_SUCCESS;
}
static NTSTATUS bus_initialize(void *c, SDBUS_INTERFACE_PARAMETERS *p)
{
    CHECK(c == &bus && p->Size == sizeof(*p) && p->TargetObject);
    CHECK(p->DeviceGeneratesInterrupts && !p->CallbackAtDpcLevel);
    bus.parameters = *p;
    return STATUS_SUCCESS;
}
NTSTATUS SdBusOpenInterface(PDEVICE_OBJECT pdo, SDBUS_INTERFACE_STANDARD *i,
                            USHORT size, USHORT version)
{
    CHECK(pdo && size == sizeof(*i) && version == SDBUS_INTERFACE_VERSION);
    *i = (SDBUS_INTERFACE_STANDARD){ size, version, &bus, bus_reference,
        bus_dereference, bus_initialize, bus_acknowledge };
    bus.references++;
    return STATUS_SUCCESS;
}

NTSTATUS SdBusSubmitRequest(PVOID context, SDBUS_REQUEST_PACKET *p)
{
    CHECK(context == &bus && bus.references == 1);
    if (bus.requests++ == bus.fail_at)
        return bus.failure;
    if (p->RequestFunction != SDRF_DEVICE_COMMAND) {
        void *value = p->Parameters.GetSetProperty.Buffer;
        ULONG length = p->Parameters.GetSetProperty.Length;

        switch (p->Parameters.GetSetProperty.Property) {
        case SDP_FUNCTION_NUMBER:
            CHECK(p->RequestFunction == SDRF_GET_PROPERTY && length == 1);
            *(UCHAR *)value = bus.function;
            break;
        case SDP_FUNCTION_BLOCK_LENGTH:
            CHECK(p->RequestFunction == SDRF_SET_PROPERTY && length == 2);
            memcpy(&bus.block, value, 2);
            break;
        case SDP_FUNCTION_INT_ENABLE:
            CHECK(p->RequestFunction == SDRF_SET_PROPERTY && length == 1);
            bus.enabled = *(BOOLEAN *)value;
            break;
        default:
            CHECK(!"unknown property");
        }
        return STATUS_SUCCESS;
    }
    bus.commands++;
    CHECK(p->Parameters.DeviceCommand.CmdDesc.ResponseType == SDRT_5);
    p->ResponseLength = 4;
    p->ResponseData.AsUCHAR[1] = bus.bad_response ? 0x40 : 0x10;
    if (p->Parameters.DeviceCommand.CmdDesc.Cmd == SDCMD_IO_RW_DIRECT) {
        SD_RW_DIRECT_ARGUMENT a = { .u.AsULONG = p->Parameters.DeviceCommand.Argument };
        UCHAR *r = &bus.registers[a.u.bits.Function][a.u.bits.Address % 32];

        CHECK(p->Parameters.DeviceCommand.CmdDesc.TransferType == SDTT_CMD_ONLY);
        CHECK(!p->Parameters.DeviceCommand.Mdl && !p->Parameters.DeviceCommand.Length);
        if (a.u.bits.WriteToDevice)
            *r = (UCHAR)a.u.bits.Data;
        p->ResponseData.AsUCHAR[0] = *r;
    } else {
        SD_RW_EXTENDED_ARGUMENT a = { .u.AsULONG = p->Parameters.DeviceCommand.Argument };
        PMDL mdl = p->Parameters.DeviceCommand.Mdl;
        ULONG length = a.u.bits.Count * (a.u.bits.BlockMode ? bus.block : 1);
        int write = a.u.bits.WriteToDevice;

        CHECK(p->Parameters.DeviceCommand.CmdDesc.Cmd == SDCMD_IO_RW_EXTENDED);
        CHECK(!a.u.bits.OpCode && a.u.bits.Count && mdl->built);
        CHECK(length == p->Parameters.DeviceCommand.Length && length == mdl->length);
        CHECK(p->Parameters.DeviceCommand.CmdDesc.TransferDirection ==
              (write ? SDTD_WRITE : SDTD_READ));
        CHECK(p->Parameters.DeviceCommand.CmdDesc.TransferType ==
              (a.u.bits.BlockMode && a.u.bits.Count > 1 ?
                   SDTT_MULTI_BLOCK_NO_CMD12 : SDTT_SINGLE_BLOCK));
        if (write)
            memcpy(bus.fifo, mdl->data, length);
        else
            memcpy(mdl->data, bus.fifo, length);
        p->Information = length - (bus.short_transfer ? 4 : 0);
    }
    return STATUS_SUCCESS;
}

static void on_interrupt(void *owner)
{
    CHECK(owner == &bus && bus.masked);
    interrupts++;
    if (acknowledge_at_once) {
        bus.asserted = FALSE;
        AicCardAcknowledge(card);
    }
}
static void on_gone(void *owner, NTSTATUS status)
{
    CHECK(owner == &bus);
    gone++;
    gone_status = status;
}
static const AIC_CARD_EVENTS events = { on_interrupt, on_gone };

static void reset(void)
{
    CHECK(!bus.references && !bus.allocated && !bus.mdls);
    memset(&bus, 0, sizeof(bus));
    bus.fail_at = -1;
    bus.function = 1;
    interrupts = gone = 0;
    acknowledge_at_once = 1;
}

static void test_normal(void)
{
    static _Alignas(64) UCHAR data[512 * 512];
    UCHAR value;

    reset();
    CHECK(AicCardOpen(&bus, &events, &bus, &card) == 0);
    CHECK(AicCardFunction(card) == 1);
    /* Nothing goes to a card that has not been started. */
    CHECK(AicCardRead(card, 1, 7, &value) == STATUS_DEVICE_NOT_CONNECTED);
    CHECK(!bus.commands);
    CHECK(AicCardStart(card) == 0 && bus.block == 512 && bus.enabled);
    CHECK(AicCardStart(card) == STATUS_INVALID_DEVICE_STATE);
    for (int f = 0; f < 8; f++) {
        CHECK(AicCardWrite(card, (UCHAR)f, 7, (UCHAR)(f * 3 + 1)) == 0);
        CHECK(AicCardRead(card, (UCHAR)f, 7, &value) == 0 && value == f * 3 + 1);
    }
    CHECK(AicCardRead(card, 8, 0, &value) == STATUS_INVALID_PARAMETER);
    CHECK(AicCardWrite(card, 1, 0x20000, 0) == STATUS_INVALID_PARAMETER);
    for (ULONG n = 0; n <= sizeof(data); n += n < 1100 ? 1 : 509) {
        int valid = n && (n < 512 || (n % 512 == 0 && n / 512 <= 511));

        data[0] = (UCHAR)n;
        CHECK((AicCardTransfer(card, TRUE, 1, 0x10, data, n) == 0) == valid);
        data[0] ^= 0xff;
        CHECK((AicCardTransfer(card, FALSE, 1, 0x0f, data, n) == 0) == valid);
        CHECK(data[0] == (UCHAR)(valid ? n : n ^ 0xff));
    }
    CHECK(AicCardTransfer(card, FALSE, 1, 0, data, 512 * 511) == 0);
    CHECK(AicCardTransfer(card, FALSE, 1, 0, data + 4, 512) == STATUS_INVALID_PARAMETER);
    CHECK(AicCardTransfer(card, FALSE, 0, 0, data, 512) == STATUS_INVALID_PARAMETER);
    bus.short_transfer = 1;
    CHECK(AicCardTransfer(card, FALSE, 1, 0, data, 512) == STATUS_DEVICE_DATA_ERROR);
    bus.short_transfer = 0;
    bus.bad_response = 1;
    CHECK(AicCardWrite(card, 1, 1, 1) == STATUS_IO_DEVICE_ERROR);
    bus.bad_response = 0;
    bus.fail_allocation = 1;
    CHECK(AicCardTransfer(card, FALSE, 1, 0, data, 512) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(!gone && !bus.mdls);
    AicCardStop(card);
    AicCardStop(card);
    CHECK(!bus.enabled);
    CHECK(AicCardTransfer(card, FALSE, 1, 0, data, 512) == STATUS_DEVICE_NOT_CONNECTED);
    CHECK(AicCardStart(card) == 0);
    AicCardClose(card); /* also stops */
    AicCardClose(NULL);
}

static void test_interrupts(void)
{
    reset();
    CHECK(AicCardOpen(&bus, &events, &bus, &card) == 0);
    CHECK(AicCardStart(card) == 0);
    bus.asserted = TRUE;
    bus_interrupt();
    CHECK(interrupts == 1 && bus.acknowledged == 1);
    AicCardAcknowledge(card); /* one too many has no effect */
    CHECK(bus.acknowledged == 1);
    /* The owner is slow, and the card stops before it has acknowledged. */
    acknowledge_at_once = 0;
    bus.asserted = TRUE;
    bus_interrupt();
    CHECK(interrupts == 2 && bus.masked);
    AicCardStop(card);
    AicCardAcknowledge(card);
    CHECK(bus.masked);
    CHECK(AicCardStart(card) == 0 && !bus.masked);
    acknowledge_at_once = 1;
    bus_interrupt();
    CHECK(interrupts == 3 && !bus.masked);
    /* A callback that arrives behind Stop: ignored, and made good later. */
    AicCardStop(card);
    bus.masked = TRUE;
    bus.parameters.CallbackRoutine(card, SDBUS_INTTYPE_DEVICE);
    bus.parameters.CallbackRoutine(card, 5);
    CHECK(interrupts == 3 && bus.masked);
    CHECK(AicCardStart(card) == 0 && !bus.masked);
    AicCardClose(card);
}

/* Every request in turn fails: with an error, or because the card is gone. */
static void test_failures(void)
{
    static const NTSTATUS lost[] = { STATUS_NO_SUCH_DEVICE,
        STATUS_DEVICE_DOES_NOT_EXIST, STATUS_DEVICE_NOT_CONNECTED,
        STATUS_DEVICE_REMOVED, STATUS_DELETE_PENDING, STATUS_NO_MEDIA_IN_DEVICE };
    static _Alignas(64) UCHAR data[1024];
    UCHAR value;

    for (int kind = -1; kind < 6; kind++) {
        for (int at = 0; at < 11; at++) {
            NTSTATUS status;

            reset();
            bus.fail_at = at;
            bus.failure = kind < 0 ? STATUS_IO_TIMEOUT : lost[kind];
            status = AicCardOpen(&bus, &events, &bus, &card);
            CHECK((status == 0) == (at != 0));
            if (status) {
                CHECK(!card && !bus.references && !bus.allocated);
                continue;
            }
            status = AicCardStart(card);
            CHECK((status == 0) == (at > 2));
            for (int i = 0; i < 4; i++) {
                AicCardWrite(card, 1, 1, 1);
                AicCardTransfer(card, FALSE, 1, 0, data, 1024);
            }
            CHECK(gone == (kind >= 0));
            if (kind >= 0) {
                int requests = bus.requests;

                CHECK(gone_status == lost[kind]);
                AicCardGone(card, STATUS_DEVICE_REMOVED);
                CHECK(AicCardRead(card, 1, 1, &value) == STATUS_DEVICE_NOT_CONNECTED);
                CHECK(gone == 1 && bus.requests == requests);
                bus.enabled = FALSE; /* as the bus driver does by itself */
            }
            AicCardStop(card);
            if (kind >= 0)
                CHECK(AicCardStart(card) == STATUS_DEVICE_NOT_CONNECTED);
            AicCardClose(card);
        }
    }
    reset();
    bus.function = 0;
    CHECK(AicCardOpen(&bus, &events, &bus, &card) == STATUS_DEVICE_CONFIGURATION_ERROR);
    reset();
    bus.fail_allocation = 1;
    CHECK(AicCardOpen(&bus, &events, &bus, &card) == STATUS_INSUFFICIENT_RESOURCES);
    reset();
}

int main(void)
{
    test_normal();
    test_interrupts();
    test_failures();
    printf("sdio card: %ld checks passed\n", checks);
    return 0;
}
