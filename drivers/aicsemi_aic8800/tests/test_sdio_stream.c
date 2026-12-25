/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The upper half of bus/sdio_kmdf.c, with the real aic_sdio.c, against a
 * simulated chip behind a simulated SD bus driver. That one has a thread of its
 * own for the interrupt, so callbacks, the worker and the senders really run at
 * the same time.
 */
#include "../bus/sdio_kmdf.c"
#include <stdio.h>

static long checks;
#define CHECK(x) do { __atomic_add_fetch(&checks, 1, __ATOMIC_RELAXED); if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
/* Until x holds; far longer than any wait of the driver. */
#define UNTIL(x) do { for (int n_ = 0; !(x); n_++) { \
    CHECK(n_ < 20000 || !#x); fake_rest(2000); } } while (0)
#define GET(x) __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define SET(x, v) __atomic_store_n(&(x), v, __ATOMIC_SEQ_CST)

/* ---- The chip and the bus driver ----------------------------------------- */

enum { WAITING = 128, FN_MAX = 3 };
typedef struct { UCHAR *bytes; ULONG length; UCHAR status; } transfer;
static struct {
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    pthread_t thread;
    SDBUS_INTERFACE_PARAMETERS parameters;
    int open, quit, calling, masked, allocated, fail_allocation, fail_open;
    BOOLEAN enabled;
    UCHAR function;

    UCHAR chip, v3;
    UCHAR common[1024], reg[FN_MAX][32];
    transfer fifo[FN_MAX][WAITING];
    int count[FN_MAX];
    int credits;
    int running, start_requests, after_start; /* requests refused then */
    int silent;     /* the boot ROM does not answer */
    int late;       /* it answers only after the driver has looked */
    transfer answer; /* of that kind */
    int answer_function, ready_after; /* reads; below 0: never */
    int lost;       /* interrupts that nobody sees */
    int gone;       /* requests fail as for a removed card */
    int broken;     /* requests fail with a time-out */
    int gone_after; /* so many requests */
    int error_every;

    int requests, calls, acknowledged, early, looks;
    int messages, frames, largest, bad_order, blocks;
    ULONG next_frame;
    UCHAR last[1536];
    ULONG last_length;
} b;

static UCHAR r_status(void) { return b.v3 ? 0x04 : 0x12; }
static UCHAR r_length(void) { return b.v3 ? 0x05 : 0x02; }
static UCHAR r_credits(void) { return b.v3 ? 0x03 : 0x0a; }
static UCHAR r_wakeup(void) { return b.v3 ? 0x02 : 0x09; }
static UCHAR r_interrupt(void) { return b.v3 ? 0x00 : 0x04; }

static void lock(void) { CHECK(!pthread_mutex_lock(&b.mutex)); }
static void unlock(void) { pthread_mutex_unlock(&b.mutex); }
/* Fields of b, while the threads run. */
static int peek(const int *field)
{
    int value;

    lock();
    value = *field;
    unlock();
    return value;
}
static int poke(int *field, int value)
{
    lock();
    *field = value;
    unlock();
    return 0;
}

void ExInitializeRundownProtection(EX_RUNDOWN_REF *r) { r->down = r->users = 0; }
void ExReInitializeRundownProtection(EX_RUNDOWN_REF *r)
{
    lock();
    CHECK(r->down && !r->users);
    r->down = 0;
    unlock();
}
BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *r)
{
    BOOLEAN ok;

    lock();
    ok = !r->down;
    r->users += ok;
    unlock();
    return ok;
}
void ExReleaseRundownProtection(EX_RUNDOWN_REF *r)
{
    lock();
    CHECK(r->users-- > 0);
    pthread_cond_broadcast(&b.changed);
    unlock();
}
void ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r)
{
    CHECK(!KeGetCurrentIrql());
    lock();
    r->down = 1;
    while (r->users)
        pthread_cond_wait(&b.changed, &b.mutex);
    unlock();
}

/* As the pool: whole pages for a page and more. */
void *ExAllocatePool2(int flags, size_t size, ULONG tag)
{
    void *p;

    (void)tag;
    CHECK(flags == POOL_FLAG_NON_PAGED);
    lock();
    if (b.fail_allocation && !--b.fail_allocation) {
        unlock();
        return NULL;
    }
    b.allocated++;
    unlock();
    CHECK(!posix_memalign(&p, size >= 4096 ? 4096 : 16, size));
    memset(p, 0, size);
    return p;
}
void ExFreePoolWithTag(void *p, ULONG tag)
{
    (void)tag;
    lock();
    b.allocated--;
    unlock();
    free(p);
}
PMDL IoAllocateMdl(void *data, ULONG length, int secondary, int quota, void *irp)
{
    PMDL mdl = calloc(1, sizeof(*mdl));

    CHECK(!secondary && !quota && !irp);
    mdl->data = data;
    mdl->length = length;
    return mdl;
}
void MmBuildMdlForNonPagedPool(PMDL mdl) { mdl->built = 1; }
void IoFreeMdl(PMDL mdl) { free(mdl); }

static int asserted(void)
{
    return b.count[1] && b.reg[1][r_interrupt()] && !b.lost;
}

static void offer(int function, const void *bytes, ULONG length);
static void *bus_thread(void *unused)
{
    (void)unused;
    lock();
    while (!b.quit) {
        if (b.answer.bytes && b.looks) {
            offer(b.answer_function, b.answer.bytes, b.answer.length);
            free(b.answer.bytes);
            b.answer.bytes = NULL;
        }
        if (!b.enabled || !asserted() || b.masked || b.gone) {
            pthread_cond_wait(&b.changed, &b.mutex);
            continue;
        }
        b.masked = b.calling = 1;
        b.calls++;
        unlock();
        b.parameters.CallbackRoutine(b.parameters.CallbackRoutineContext, SDBUS_INTTYPE_DEVICE);
        lock();
        b.calling = 0;
        pthread_cond_broadcast(&b.changed);
    }
    unlock();
    return NULL;
}
static void bus_reference(void *c) { (void)c; }
static void bus_dereference(void *c)
{
    CHECK(c == &b);
    lock();
    b.quit = 1;
    pthread_cond_broadcast(&b.changed);
    unlock();
    pthread_join(b.thread, NULL);
    b.open--;
}
static NTSTATUS bus_acknowledge(void *c)
{
    CHECK(c == &b);
    lock();
    CHECK(b.masked);
    b.masked = 0;
    b.acknowledged++;
    if (b.count[1])
        b.early++;
    pthread_cond_broadcast(&b.changed);
    unlock();
    return STATUS_SUCCESS;
}
static NTSTATUS bus_initialize(void *c, SDBUS_INTERFACE_PARAMETERS *p)
{
    CHECK(c == &b);
    b.parameters = *p;
    return STATUS_SUCCESS;
}
NTSTATUS SdBusOpenInterface(PDEVICE_OBJECT pdo, SDBUS_INTERFACE_STANDARD *i, USHORT size, USHORT version)
{
    CHECK(pdo && size == sizeof(*i));
    if (b.fail_open)
        return STATUS_NOT_SUPPORTED;
    *i = (SDBUS_INTERFACE_STANDARD){ size, version, &b, bus_reference,
        bus_dereference, bus_initialize, bus_acknowledge };
    b.open++;
    b.quit = 0;
    CHECK(!pthread_create(&b.thread, NULL, bus_thread, NULL));
    return STATUS_SUCCESS;
}

/* The lock is held. */
static void offer(int function, const void *bytes, ULONG length)
{
    transfer *t = &b.fifo[function][b.count[function]++];
    const ULONG blocks = (length + 511) / 512;

    CHECK(b.count[function] <= WAITING);
    t->length = blocks * 512;
    t->bytes = calloc(1, t->length);
    memcpy(t->bytes, bytes, length);
    t->status = (UCHAR)blocks;
    pthread_cond_broadcast(&b.changed);
}
static void chip_sends(const void *bytes, ULONG length)
{
    lock();
    offer(1, bytes, length);
    unlock();
}

static void rom_message(const UCHAR *m)
{
    const ULONG id = m[8] | (ULONG)m[9] << 8;
    UCHAR reply[24] = { 20, 0, 0x11 };

    reply[4] = (UCHAR)(id + 1);
    reply[5] = (UCHAR)((id + 1) >> 8);
    reply[10] = 8;
    memcpy(reply + 16, m + 16, 8);
    if (id == AIC_DBG_START_APP_REQ) {
        b.start_requests++;
        b.running = 1;
        b.reg[1][r_interrupt()] = 0; /* the firmware sets the interface up again */
        return;
    }
    if (b.silent)
        return;
    b.answer_function = b.chip == AIC_CHIP_DCDW ? 2 : 1;
    if (!b.late) {
        offer(b.answer_function, reply, sizeof(reply));
        return;
    }
    b.answer.length = sizeof(reply);
    b.answer.bytes = malloc(sizeof(reply));
    memcpy(b.answer.bytes, reply, sizeof(reply));
    b.looks = 0;
}

/* The firmware or the boot ROM takes a transfer apart. */
static void chip_takes(const UCHAR *data, ULONG length)
{
    int frames = 0;
    ULONG at = 0;

    while (at + 4 <= length) {
        const ULONG size = data[at] | (ULONG)(data[at + 1] & 0x0f) << 8;
        ULONG n;

        if (!size)
            break;
        CHECK(at + 4 + size <= length);
        if (data[at + 2] == 0x11) {
            b.messages++;
            memcpy(b.last, data + at, 4 + size);
            b.last_length = 4 + size;
            if (!b.running)
                rom_message(data + at);
        } else {
            CHECK(b.running && data[at + 2] == 1);
            memcpy(&n, data + at + 4, 4);
            /* Some may be missing after an error, but none comes twice. */
            if (n < b.next_frame)
                b.bad_order++;
            b.next_frame = n + 1;
            b.frames++;
            frames++;
            b.credits--;
            CHECK(b.credits >= 2);
        }
        at += (4 + size + 3) & ~3u;
    }
    if (frames > b.largest)
        b.largest = frames;
}

static UCHAR direct(int function, ULONG address, int write, UCHAR value)
{
    if (!function) {
        CHECK(address < sizeof(b.common));
        if (write)
            b.common[address] = value;
        if (address == 3 && !b.ready_after)
            b.common[3] = b.common[2];
        if (address == 3 && b.ready_after > 0)
            b.ready_after--;
        if (address == 2 && write && (value & ~b.common[3]) == 0)
            b.common[3] = value;
        return b.common[address];
    }
    CHECK(function < FN_MAX && address < 32 && (b.common[3] & 1 << function));
    if (write) {
        b.reg[function][address] = value;
        if (address == r_wakeup())
            b.reg[1][b.v3 ? 1 : 5] |= 0x10;
        if (address == r_interrupt())
            pthread_cond_broadcast(&b.changed);
        return value;
    }
    if (address == r_status() && function == 1)
        b.looks++, pthread_cond_broadcast(&b.changed);
    if (address == r_status())
        return b.count[function] ? b.fifo[function][0].status : 0;
    if (address == r_length())
        return 0;
    if (address == r_credits())
        return (UCHAR)b.credits;
    return b.reg[function][address];
}

NTSTATUS SdBusSubmitRequest(PVOID context, SDBUS_REQUEST_PACKET *p)
{
    NTSTATUS status = STATUS_SUCCESS;

    CHECK(context == &b && !KeGetCurrentIrql());
    lock();
    CHECK(b.open == 1);
    b.requests++;
    if (b.gone_after && !--b.gone_after)
        b.gone = 1;
    if (b.gone || b.broken)
        status = b.gone ? STATUS_NO_SUCH_DEVICE : STATUS_IO_TIMEOUT;
    else if (b.error_every && b.requests % b.error_every == 0)
        status = STATUS_IO_TIMEOUT;
    else if (b.running && b.after_start && p->RequestFunction == SDRF_DEVICE_COMMAND) {
        b.after_start--;
        status = STATUS_IO_TIMEOUT;
    }
    if (status) {
        unlock();
        return status;
    }
    if (p->RequestFunction != SDRF_DEVICE_COMMAND) {
        void *value = p->Parameters.GetSetProperty.Buffer;

        switch (p->Parameters.GetSetProperty.Property) {
        case SDP_FUNCTION_NUMBER:
            *(UCHAR *)value = b.function;
            break;
        case SDP_FUNCTION_BLOCK_LENGTH:
            break;
        case SDP_FUNCTION_INT_ENABLE:
            b.enabled = *(BOOLEAN *)value;
            pthread_cond_broadcast(&b.changed);
            break;
        }
    } else if (p->Parameters.DeviceCommand.CmdDesc.Cmd == SDCMD_IO_RW_DIRECT) {
        SD_RW_DIRECT_ARGUMENT a = { .u.AsULONG = p->Parameters.DeviceCommand.Argument };

        p->ResponseLength = 4;
        p->ResponseData.AsUCHAR[0] = direct(a.u.bits.Function, a.u.bits.Address,
                                            a.u.bits.WriteToDevice, (UCHAR)a.u.bits.Data);
    } else {
        SD_RW_EXTENDED_ARGUMENT a = { .u.AsULONG = p->Parameters.DeviceCommand.Argument };
        PMDL mdl = p->Parameters.DeviceCommand.Mdl;
        const int f = a.u.bits.Function;

        CHECK(mdl->built && a.u.bits.BlockMode && f < FN_MAX && (b.common[3] & 1 << f));
        /* The block length of the other functions is not the bus driver's. */
        CHECK(f == b.function || b.common[0x100 * f + 0x10] + 256 * b.common[0x100 * f + 0x11] == 512);
        b.blocks += (int)a.u.bits.Count;
        if (a.u.bits.WriteToDevice) {
            chip_takes(mdl->data, mdl->length);
        } else {
            transfer *t = &b.fifo[f][0];

            CHECK(b.count[f] && t->length == mdl->length);
            memcpy(mdl->data, t->bytes, t->length);
            free(t->bytes);
            memmove(t, t + 1, (size_t)--b.count[f] * sizeof(*t));
        }
        p->Information = mdl->length;
    }
    unlock();
    return STATUS_SUCCESS;
}

/* ---- Instead of chip/aic_load.c ------------------------------------------ */

static aic_load_status load_result;
static int load_exchanges;
void aic_load_init(aic_loader *l, const aic_load_ops *ops, void *context, const aic_device_id *id)
{
    memset(l, 0, sizeof(*l));
    l->ops = ops;
    l->context = context;
    l->device = id;
}
aic_load_status aic_load(aic_loader *l)
{
    const uint8_t *bytes;
    uint32_t size;
    uint8_t hash[AIC_SHA256_SIZE];
    uint16_t id, length;

    l->callback_status = l->ops->image(l->context, NULL, &bytes, &size, hash);
    if (l->callback_status)
        return AIC_LOAD_BUS;
    l->ops->delay(l->context, 3);
    for (int i = 0; i < load_exchanges; i++) {
        memset(l->request, i, 1032);
        l->callback_status = l->ops->send(l->context, AIC_DBG_MEM_BLOCK_WRITE_REQ, l->request, 1032);
        if (!l->callback_status)
            l->callback_status = l->ops->receive(l->context, &id, l->reply, sizeof(l->reply), &length);
        if (l->callback_status)
            return AIC_LOAD_BUS;
        CHECK(id == AIC_DBG_MEM_BLOCK_WRITE_CFM && length == 8 && l->reply[7] == (UCHAR)i);
    }
    if (load_result)
        return load_result;
    l->callback_status = l->ops->send(l->context, AIC_DBG_START_APP_REQ, l->request, 8);
    return l->callback_status ? AIC_LOAD_BUS : AIC_LOAD_OK;
}
static NTSTATUS image_status;
static int get_image(void *context, const aic_firmware *f, const uint8_t **bytes, uint32_t *size, uint8_t hash[AIC_SHA256_SIZE])
{
    CHECK(context == &b && !f && bytes && size && hash);
    return image_status;
}

/* ---- The owner ------------------------------------------------------------ */

static AIC_SDIO *sdio;
static AIC_BUS_LINK link;
static int owner, stopped;
static int received, received_bytes, failed, sent, sent_ok, sent_cancelled;
static NTSTATUS failed_status, sent_status;
static ULONG sent_next; /* contexts of data frames come back in order */

static void on_received(PVOID o, BOOLEAN message, const UCHAR *data, ULONG length)
{
    CHECK(o == &owner && !message && length && !GET(stopped) && !KeGetCurrentIrql());
    SET(received_bytes, received_bytes + data[8]);
    __atomic_add_fetch(&received, 1, __ATOMIC_SEQ_CST);
}
static void on_failed(PVOID o, NTSTATUS status)
{
    CHECK(o == &owner && !GET(stopped));
    failed_status = status;
    __atomic_add_fetch(&failed, 1, __ATOMIC_SEQ_CST);
}
static void on_sent(PVOID o, PVOID context, NTSTATUS status)
{
    CHECK(o == &owner && !GET(stopped));
    if (context) {
        CHECK((ULONG)(ULONG_PTR)context == sent_next + 1);
        sent_next++;
    }
    if (!status)
        __atomic_add_fetch(&sent_ok, 1, __ATOMIC_SEQ_CST);
    if (status == STATUS_CANCELLED)
        __atomic_add_fetch(&sent_cancelled, 1, __ATOMIC_SEQ_CST);
    if (status)
        sent_status = status;
    __atomic_add_fetch(&sent, 1, __ATOMIC_SEQ_CST);
}
static const AIC_STREAM_EVENTS events = { on_received, on_failed, on_sent };

static void power_on(void)
{
    lock();
    for (int f = 0; f < FN_MAX; f++) {
        while (b.count[f])
            free(b.fifo[f][--b.count[f]].bytes);
    }
    memset(b.common, 0, sizeof(b.common));
    memset(b.reg, 0, sizeof(b.reg));
    b.common[2] = b.common[3] = 2; /* function 1, by the bus driver */
    b.running = 0;
    b.next_frame = 0;
    b.credits = 40;
    unlock();
    sent_next = 0;
}
static void plug(UCHAR chip)
{
    CHECK(!b.open && !b.allocated && !fake_threads && !fake_timers);
    power_on();
    pthread_mutex_destroy(&b.mutex);
    pthread_cond_destroy(&b.changed);
    memset(&b, 0, sizeof(b));
    pthread_mutex_init(&b.mutex, NULL);
    pthread_cond_init(&b.changed, NULL);
    b.function = 1;
    b.chip = chip;
    b.v3 = chip != AIC_CHIP_8800 && chip != AIC_CHIP_DCDW;
    power_on();
    image_status = 0;
    load_result = AIC_LOAD_OK;
    load_exchanges = 5;
    stopped = received = received_bytes = failed = sent = sent_ok = sent_cancelled = 0;
    failed_status = sent_status = 0;
}
static const aic_device_id *device_of(UCHAR chip)
{
    const aic_device_id *id;

    for (size_t i = 0; (id = aic_sdio_device_get(i)) != NULL; i++) {
        if (id->chip == chip)
            return id;
    }
    abort();
}
static void open_device(UCHAR chip)
{
    plug(chip);
    CHECK(AicSdioOpen(&b, device_of(chip), &sdio) == 0);
    CHECK(AicBusCreateSdio(sdio, &events, &owner, &link) == 0);
}
static void start(void)
{
    SET(stopped, 0);
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == 0);
    CHECK(link.Operations->Start(link.Stream) == 0);
}
static void open_and_start(UCHAR chip)
{
    open_device(chip);
    start();
}
static void stop(void)
{
    link.Operations->Stop(link.Stream);
    SET(stopped, 1);
    lock();
    CHECK(!b.enabled || b.gone || b.broken);
    CHECK(!b.reg[1][r_interrupt()] || b.gone || b.broken);
    unlock();
    CHECK(!fake_threads);
}
static void close_device(void)
{
    link.Operations->Delete(link.Stream);
    SET(stopped, 1);
    AicSdioClose(sdio);
    CHECK(!b.open && !b.allocated && !fake_threads && !fake_timers);
}
/* A data frame with its number, at most this long. */
static ULONG make_frame(UCHAR *data, ULONG number)
{
    const ULONG size = 60 + number * 52 % 1400;

    memset(data, 0x55, 4 + size);
    data[0] = (UCHAR)size;
    data[1] = (UCHAR)(size >> 8);
    data[2] = 1;
    data[3] = 0;
    memcpy(data + 4, &number, 4);
    return 4 + size;
}
static BOOLEAN send_frame(ULONG number)
{
    ULONG capacity;
    UCHAR *data;
    PVOID s = link.Operations->Take(link.Stream, FALSE, &data, &capacity);

    if (!s)
        return FALSE;
    CHECK(capacity == 1536);
    for (ULONG i = 0; i < capacity; i++)
        CHECK(!data[i]);
    return link.Operations->Submit(s, make_frame(data, number), (PVOID)(ULONG_PTR)(number + 1)) == 0;
}
static NTSTATUS send_message(UCHAR tag)
{
    UCHAR m[64] = { 60, 0, 0x11 };

    m[20] = tag;
    return link.Operations->Send(link.Stream, TRUE, m, sizeof(m));
}

/* ---- Tests ---------------------------------------------------------------- */

static void test_find(void)
{
    static const struct { const char *text; int chip; } t[] = {
        { "SD\\VID_C8A1&PID_0082&FN_1|SD\\VID_C8A1&PID_0082||", AIC_CHIP_D80 },
        { "SD\\VID_c8a1&PID_c08d&FN_1||", AIC_CHIP_DCDW },
        { "sd\\vid_5449&pid_0145", AIC_CHIP_8800 },
        { "SD\\VID_C8A1&PID_9081||", AIC_CHIP_D80N },
        { "SD\\VID_C8A1&PID_9999||", -1 },
        { "SD\\VID_1234&PID_0082||", -1 },
        { "SD\\VID_C8A1&PID_008", -1 },
        { "SD\\VID_C8A1&PID_00G2||", -1 },
        { "SD\\VID_C8A1||", -1 },
        { "", -1 },
    };
    const aic_device_id *id;
    char longer[400];

    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        fake_hardware_id = t[i].text;
        if (t[i].chip < 0) {
            CHECK(AicSdioFind(&b, &id) == STATUS_NOT_SUPPORTED && !id);
        } else {
            CHECK(AicSdioFind(&b, &id) == 0);
            CHECK(id->bus == AIC_BUS_SDIO && id->chip == t[i].chip);
        }
    }
    memset(longer, 'x', sizeof(longer) - 1);
    longer[sizeof(longer) - 1] = 0;
    fake_hardware_id = longer;
    CHECK(AicSdioFind(&b, &id) < 0 && !id);
    /* One that fills the buffer, and ends in the middle of a key. */
    longer[256] = 0;
    memcpy(longer + 254, "PI", 2);
    CHECK(AicSdioFind(&b, &id) == STATUS_NOT_SUPPORTED && !id);
}

static void test_open(void)
{
    AIC_BUS_LINK other;

    plug(AIC_CHIP_D80);
    CHECK(AicSdioOpen(&b, NULL, &sdio) == STATUS_NOT_SUPPORTED && !sdio);
    CHECK(AicSdioOpen(&b, aic_device_get(0), &sdio) == STATUS_NOT_SUPPORTED);
    for (int i = 1; i <= 5; i++) {
        b.fail_allocation = i;
        CHECK(AicSdioOpen(&b, device_of(AIC_CHIP_D80), &sdio) == STATUS_INSUFFICIENT_RESOURCES);
        CHECK(!sdio && !b.allocated && !fake_timers && !b.open);
        b.fail_allocation = 0;
    }
    fake_fail_timer = 1;
    CHECK(AicSdioOpen(&b, device_of(AIC_CHIP_D80), &sdio) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(!b.allocated && !b.open);
    b.fail_open = 1;
    CHECK(AicSdioOpen(&b, device_of(AIC_CHIP_D80), &sdio) == STATUS_NOT_SUPPORTED);
    b.fail_open = 0;
    b.function = 2;
    CHECK(AicSdioOpen(&b, device_of(AIC_CHIP_D80), &sdio) == STATUS_NOT_SUPPORTED);
    CHECK(!b.allocated && !b.open && !fake_timers);
    AicSdioClose(NULL);

    open_device(AIC_CHIP_D80);
    CHECK(AicBusCreateSdio(sdio, &events, &owner, &other) == STATUS_INVALID_DEVICE_STATE);
    CHECK(link.Layout == AIC_TX_SDIO && link.DataSplit == AIC_SPLIT_SDIO && link.DataSends == 64);
    CHECK(link.Operations->Start(link.Stream) == STATUS_DEVICE_NOT_READY);
    CHECK(send_message(1) == STATUS_DEVICE_NOT_CONNECTED && !send_frame(0));
    link.Operations->Stop(link.Stream);
    link.Operations->Stop(link.Stream);
    close_device();
    open_device(AIC_CHIP_8800);
    CHECK(link.Layout == AIC_TX_SDIO_OLD);
    close_device();
}

static void test_load(void)
{
    static const UCHAR all[] = { AIC_CHIP_8800, AIC_CHIP_DCDW, AIC_CHIP_D80, AIC_CHIP_D80N, AIC_CHIP_D80X2 };
    static const struct { aic_load_status result; NTSTATUS status; } t[] = {
        { AIC_LOAD_BUS, STATUS_UNSUCCESSFUL },
        { AIC_LOAD_PROTOCOL, STATUS_DEVICE_PROTOCOL_ERROR },
        { AIC_LOAD_ECHO, STATUS_DEVICE_PROTOCOL_ERROR },
        { AIC_LOAD_REFUSED, STATUS_DEVICE_PROTOCOL_ERROR },
        { AIC_LOAD_UNSUPPORTED, STATUS_NOT_SUPPORTED },
        { AIC_LOAD_FIRMWARE, STATUS_INVALID_IMAGE_HASH },
        { AIC_LOAD_TIMEOUT, STATUS_IO_TIMEOUT },
    };
    static aic_loader loader;
    ULONGLONG since;

    for (size_t i = 0; i < sizeof(all); i++) {
        const int two = i < 2; /* functions */

        open_device(all[i]);
        load_exchanges = 40;
        for (int round = 0; round < 3; round++) {
            CHECK(AicSdioLoad(sdio, get_image, &b, round ? &loader : NULL) == 0);
            CHECK(!loader.context && b.running && b.start_requests == round + 1);
            CHECK(b.common[2] == (two ? 6 : 2));
            /* Without a reset in between there is nothing to talk to. */
            CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_INVALID_DEVICE_STATE);
            if (round == 1) {
                CHECK(link.Operations->Start(link.Stream) == 0);
                CHECK(link.Operations->Start(link.Stream) == STATUS_INVALID_DEVICE_STATE);
                CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_INVALID_DEVICE_STATE);
                CHECK(sdio->Chip.running && sdio->Chip.started);
            }
            stop();
            CHECK(b.common[2] == 2 && !b.enabled);
            CHECK(link.Operations->Start(link.Stream) == STATUS_DEVICE_NOT_READY);
            power_on();
        }
        close_device();
    }

    open_device(AIC_CHIP_D80);
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        load_result = t[i].result;
        CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == t[i].status);
        CHECK(!b.enabled && link.Operations->Start(link.Stream) == STATUS_DEVICE_NOT_READY);
        power_on();
    }
    load_result = AIC_LOAD_OK;
    image_status = STATUS_CANCELLED;
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_CANCELLED);
    image_status = 0;
    b.fail_allocation = 1;
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_INSUFFICIENT_RESOURCES);
    /* A boot ROM that says nothing, one without room, and a dead bus. */
    power_on();
    b.silent = 1;
    since = KeQueryInterruptTime();
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_IO_TIMEOUT);
    CHECK(KeQueryInterruptTime() - since >= 10000ULL * AIC_LOAD_REPLY_MS);
    b.silent = 0;
    power_on();
    b.credits = 0;
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_IO_TIMEOUT);
    power_on();
    b.broken = 1;
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_IO_TIMEOUT);
    b.broken = 0;
    /* The firmware takes a while, or never gets there. */
    power_on();
    b.after_start = 3;
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == 0);
    stop();
    power_on();
    b.after_start = 1000;
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_DEVICE_NOT_READY);
    CHECK(!b.enabled || b.after_start);
    b.after_start = 0;
    power_on();
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == 0);
    fake_fail_thread = 1;
    CHECK(link.Operations->Start(link.Stream) == STATUS_INSUFFICIENT_RESOURCES);
    CHECK(send_message(1) == STATUS_DEVICE_NOT_CONNECTED);
    CHECK(link.Operations->Start(link.Stream) == 0);
    close_device();

    /* An answer that is not there at the first look: every one interrupts. */
    for (int i = 0; i < 2; i++) {
        open_device(AIC_CHIP_D80);
        b.late = 1;
        load_exchanges = 40;
        CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == 0);
        lock();
        CHECK(b.calls > 3 && b.acknowledged > 3);
        unlock();
        close_device();
    }

    /* A function takes a while, or for ever, until it is ready. The one of the
     * device object stays on if the bus driver leaves that to us. */
    open_device(AIC_CHIP_DCDW);
    b.common[2] = b.common[3] = 0;
    b.ready_after = 7;
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == 0);
    CHECK(b.common[2] == 6 && !b.common[0x110] && b.common[0x211] == 2);
    stop();
    CHECK(b.common[2] == 2);
    power_on();
    b.ready_after = -1;
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_IO_DEVICE_ERROR);
    CHECK(!b.enabled && b.common[2] == 2);
    close_device();

    /* The card goes away at any point of loading. */
    for (int at = 1; at < 160; at += 1 + at / 8) {
        NTSTATUS status;

        open_device(AIC_CHIP_DCDW);
        b.gone_after = at;
        status = AicSdioLoad(sdio, get_image, &b, NULL);
        CHECK(status == (b.gone ? STATUS_DEVICE_NOT_CONNECTED : 0));
        if (b.gone) {
            CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_DEVICE_NOT_CONNECTED);
            CHECK(link.Operations->Start(link.Stream) == STATUS_DEVICE_NOT_CONNECTED);
        }
        CHECK(!failed);
        close_device();
    }
}

static int producing;
static void *data_thread(void *count)
{
    for (ULONG i = 0; i < (ULONG)(ULONG_PTR)count;) {
        if (send_frame(i))
            i++;
        else
            fake_rest(200);
    }
    return NULL;
}
static void *message_thread(void *count)
{
    for (int i = 0; i < (int)(ULONG_PTR)count;) {
        const NTSTATUS status = send_message((UCHAR)i);

        if (!status)
            i++;
        else
            CHECK(status == STATUS_DEVICE_BUSY);
        fake_rest(300);
    }
    return NULL;
}
static void *card_thread(void *count)
{
    UCHAR data[3000] = { 0 };

    for (int i = 0; i < (int)(ULONG_PTR)count;) {
        lock();
        b.credits = b.credits < 60 ? b.credits + 9 : b.credits;
        if (b.count[1] < 100) {
            data[8] = (UCHAR)(i % 7);
            offer(1, data, 100 + (ULONG)i * 37 % 2900);
            i++;
        }
        unlock();
        if (i % 16 == 0)
            fake_rest(200);
    }
    while (GET(producing)) {
        lock();
        b.credits = 60;
        unlock();
        fake_rest(200);
    }
    return NULL;
}

static void test_traffic(UCHAR chip)
{
    enum { DATA = 3000, MESSAGES = 300, TRANSFERS = 2000 };
    pthread_t threads[3];
    AIC_PIPE_HEALTH health;
    int bytes = 0;

    open_and_start(chip);
    SET(producing, 1);
    pthread_create(&threads[0], NULL, data_thread, (void *)(ULONG_PTR)DATA);
    pthread_create(&threads[1], NULL, message_thread, (void *)(ULONG_PTR)MESSAGES);
    pthread_create(&threads[2], NULL, card_thread, (void *)(ULONG_PTR)TRANSFERS);
    pthread_join(threads[0], NULL);
    pthread_join(threads[1], NULL);
    UNTIL(GET(sent) == DATA + MESSAGES);
    SET(producing, 0);
    pthread_join(threads[2], NULL);
    UNTIL(GET(received) == TRANSFERS);
    CHECK(!failed && sent_ok == sent);
    for (int i = 0; i < TRANSFERS; i++)
        bytes += i % 7;
    CHECK(received_bytes == bytes);
    link.Operations->Health(link.Stream, FALSE, &health);
    CHECK(health.Receives == 1 && health.Received == TRANSFERS && !health.Sends);
    stop();
    CHECK(b.frames == DATA && !b.bad_order && b.messages >= MESSAGES);
    CHECK(b.largest > 1 && b.largest <= 32);
    CHECK(b.acknowledged <= b.calls);
    for (ULONG i = 0; i < SDIO_SENDS * SDIO_SEND_SIZE; i++)
        CHECK(!sdio->Buffers[i]);
    for (ULONG i = 0; i < sizeof(sdio->Chip.message); i++)
        CHECK(!sdio->Chip.message[i]);
    close_device();
}

/* More than one call of aic_sdio_run() takes: one interrupt is enough, and it
 * is acknowledged only when the FIFO is empty. */
static void test_acknowledge(void)
{
    UCHAR data[600] = { 0 };

    open_and_start(AIC_CHIP_D80);
    fake_rest(20000);
    lock();
    CHECK(!b.masked);
    b.calls = b.early = 0;
    for (int i = 0; i < 100; i++)
        offer(1, data, sizeof(data));
    unlock();
    UNTIL(GET(received) == 100);
    fake_rest(20000);
    lock();
    CHECK(b.calls == 1 && !b.early && !b.masked);
    unlock();
    close_device();
}

static void test_no_credit(void)
{
    AIC_PIPE_HEALTH health;
    ULONG i = 0;

    open_and_start(AIC_CHIP_D80);
    lock();
    b.credits = 0;
    b.messages = 0;
    unlock();
    while (send_frame(i))
        i++;
    CHECK(i == 64);
    fake_rest(300000);
    poke(&b.looks, 0);
    fake_rest(100000);
    /* The wait for room is no reason to look for data all the time. */
    CHECK(peek(&b.looks) <= 3);
    CHECK(!GET(sent) && !peek(&b.frames));
    link.Operations->Health(link.Stream, FALSE, &health);
    CHECK(health.Sends == 64 && health.SendAge >= 90 && health.SendAge < 60000);
    link.Operations->Health(link.Stream, TRUE, &health);
    CHECK(!health.Sends && !health.SendAge);
    lock();
    b.credits = 200;
    unlock();
    UNTIL(GET(sent) == 64);
    CHECK(sent_ok == 64);
    lock();
    CHECK(b.largest == 32 && b.frames == 64 && !b.bad_order);
    unlock();
    CHECK(send_frame(64));
    close_device();
}

/* What is queued comes back once each, also a message that waits for room. */
static void test_cancel(void)
{
    for (int round = 0; round < 4; round++) {
        open_and_start(AIC_CHIP_D80);
        lock();
        b.credits = 0;
        unlock();
        for (ULONG i = 0; i < 40; i++)
            CHECK(send_frame(i));
        for (int i = 0; i < 8; i++)
            CHECK(!send_message((UCHAR)i));
        CHECK(send_message(9) == STATUS_DEVICE_BUSY);
        if (round & 1)
            fake_rest(5000);
        stop();
        CHECK(sent == 48 && sent_cancelled == 48 && !failed);
        for (ULONG i = 0; i < SDIO_SENDS * SDIO_SEND_SIZE; i++)
            CHECK(!sdio->Buffers[i]);
        if (round & 2) {
            /* And it works again after the power was off. */
            power_on();
            start();
            CHECK(send_frame(0) && !send_message(7));
            UNTIL(GET(sent) == 50);
            CHECK(sent_ok == 2);
        }
        close_device();
    }
}

static PVOID kept;
static void *late_thread(void *submit)
{
    fake_rest(100000);
    CHECK(!GET(stopped));
    if (submit)
        CHECK(link.Operations->Submit(kept, 64, NULL) == 0);
    else
        link.Operations->Give(kept);
    return NULL;
}
/* Stop waits for a buffer that somebody still holds. */
static void test_held(void)
{
    for (int submit = 0; submit < 2; submit++) {
        pthread_t thread;
        ULONG capacity;
        UCHAR *data;

        open_and_start(AIC_CHIP_D80);
        kept = link.Operations->Take(link.Stream, FALSE, &data, &capacity);
        CHECK(kept);
        make_frame(data, 0);
        pthread_create(&thread, NULL, late_thread, submit ? &submit : NULL);
        stop();
        pthread_join(thread, NULL);
        CHECK(sent == submit && !link.Operations->Take(link.Stream, FALSE, &data, &capacity));
        close_device();
    }
}

static void test_lost_interrupt(void)
{
    UCHAR data[100] = { 0 };

    open_and_start(AIC_CHIP_D80);
    fake_rest(20000);
    lock();
    b.lost = 1;
    unlock();
    chip_sends(data, sizeof(data));
    UNTIL(GET(received) == 1);
    CHECK(!failed);
    lock();
    CHECK(!b.calls || b.lost);
    unlock();
    /* The same while the chip has no room for what is queued. */
    lock();
    b.credits = 0;
    unlock();
    CHECK(send_frame(0));
    fake_rest(20000);
    chip_sends(data, sizeof(data));
    UNTIL(GET(received) == 2);
    CHECK(!sent);
    close_device();
}

static void test_gone(void)
{
    for (int how = 0; how < 4; how++) {
        ULONG i = 0;

        open_and_start(AIC_CHIP_D80);
        if (how & 1) {
            lock();
            b.credits = 0;
            unlock();
            while (i < 10)
                CHECK(send_frame(i++));
        }
        fake_rest(20000);
        if (how & 2) {
            lock(); /* the bus driver notices first, */
            b.gone = 1;
            unlock();
        } else {
            AicSdioGone(sdio); /* or the PnP manager */
        }
        UNTIL(GET(failed));
        CHECK(failed_status == (how & 2 ? STATUS_NO_SUCH_DEVICE : STATUS_DEVICE_NOT_CONNECTED));
        CHECK(send_message(1) == STATUS_DEVICE_NOT_CONNECTED && !send_frame(i));
        AicSdioGone(sdio);
        AicSdioGone(sdio);
        CHECK(!sent);
        poke(&b.gone, 1);
        stop();
        CHECK(failed == 1 && sent == (int)i && sent_cancelled == (int)i);
        CHECK(link.Operations->Start(link.Stream) == STATUS_DEVICE_NOT_CONNECTED);
        CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == STATUS_DEVICE_NOT_CONNECTED);
        close_device();
    }
    /* While somebody fills a buffer: it is taken back, without an event. */
    {
        ULONG capacity;
        UCHAR *data;

        open_and_start(AIC_CHIP_D80);
        kept = link.Operations->Take(link.Stream, FALSE, &data, &capacity);
        CHECK(kept);
        AicSdioGone(sdio);
        UNTIL(GET(failed));
        CHECK(link.Operations->Submit(kept, make_frame(data, 0), NULL) == STATUS_DEVICE_NOT_CONNECTED);
        poke(&b.gone, 1);
        stop();
        CHECK(!sent);
        close_device();
    }
    /* Between Load and Start. */
    open_device(AIC_CHIP_D80);
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == 0);
    AicSdioGone(sdio);
    CHECK(link.Operations->Start(link.Stream) == STATUS_DEVICE_NOT_CONNECTED && !failed);
    poke(&b.gone, 1);
    close_device();
}

static void test_errors(void)
{
    UCHAR data[100] = { 0 }, *buffer;
    ULONG capacity;
    ULONG i = 0;

    open_and_start(AIC_CHIP_D80);
    /* Now and then: some frames are lost, and each is reported. */
    lock();
    b.error_every = 7;
    unlock();
    while (i < 200) {
        if (send_frame(i))
            i++;
        else
            fake_rest(500);
        if (i % 20 == 0) {
            lock();
            b.credits = 60;
            if (b.count[1] < 50)
                offer(1, data, sizeof(data));
            unlock();
        }
    }
    lock();
    b.credits = 100;
    unlock();
    UNTIL(GET(sent) == 200 || poke(&b.credits, 100));
    CHECK(!failed && sent_ok > 50 && (sent_ok == 200 || sent_status == STATUS_IO_TIMEOUT));
    /* For good. */
    poke(&b.broken, 1);
    CHECK(send_frame(200));
    UNTIL(GET(failed));
    CHECK(failed_status == STATUS_DEVICE_HARDWARE_ERROR);
    fake_rest(20000);
    CHECK(failed == 1 && send_message(1) == STATUS_DEVICE_NOT_CONNECTED && !send_frame(201));
    CHECK(!link.Operations->Take(link.Stream, FALSE, &buffer, &capacity));
    stop();
    CHECK(sent == 201 && failed == 1);
    b.broken = 0;
    close_device();
}

static void test_submit(void)
{
    static const struct { BOOLEAN message; ULONG length; int good; } t[] = {
        { FALSE, 0, 0 }, { FALSE, 4, 0 }, { FALSE, 66, 0 }, { FALSE, 1540, 0 },
        { FALSE, 0xffffffff, 0 }, { FALSE, 1536, 1 }, { TRUE, 0, 0 },
        { TRUE, 4, 0 }, { TRUE, 1537, 0 }, { TRUE, 17, 1 }, { TRUE, 1536, 1 },
    };
    UCHAR data[1600] = { 0 }, *buffer;
    ULONG capacity;
    int good = 0;

    open_and_start(AIC_CHIP_D80N);
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        for (int copy = 0; copy < 2; copy++) {
            const ULONG size = t[i].length - 4;
            NTSTATUS status;

            memset(data, 0, sizeof(data));
            data[0] = (UCHAR)size;
            data[1] = (UCHAR)(size >> 8 & 15);
            data[2] = t[i].message ? 0x11 : 1;
            memcpy(data + 4, &good, 4);
            if (copy) {
                status = link.Operations->Send(link.Stream, t[i].message, data, t[i].length);
            } else {
                PVOID s = link.Operations->Take(link.Stream, t[i].message, &buffer, &capacity);

                CHECK(s && capacity == 1536);
                memcpy(buffer, data, 1536);
                status = link.Operations->Submit(s, t[i].length, NULL);
            }
            CHECK(status == (t[i].good ? 0 : STATUS_INVALID_PARAMETER));
            good += t[i].good;
            UNTIL(GET(sent) == good);
        }
    }
    CHECK(link.Operations->Send(link.Stream, TRUE, NULL, 20) == STATUS_INVALID_PARAMETER);
    CHECK(sent_ok == good);
    /* All buffers are still there. */
    lock();
    b.credits = 0;
    unlock();
    for (ULONG i = 0; i < 64; i++)
        CHECK(link.Operations->Take(link.Stream, FALSE, &buffer, &capacity) || !"buffer lost");
    for (ULONG i = 0; i < SDIO_SENDS; i++) {
        if (!sdio->Sends[i].Message)
            link.Operations->Give(&sdio->Sends[i]);
    }
    close_device();
}

/* An idle chip is looked at four times a second, and a dozing one not at all. */
static void test_quiet(void)
{
    int before, after;

    open_and_start(AIC_CHIP_D80);
    fake_rest(20000);
    lock();
    before = b.requests;
    unlock();
    fake_rest(2000000);
    lock();
    after = b.requests;
    unlock();
    CHECK(after > before && after - before <= 12);
    stop();
    power_on();
    SET(stopped, 0);
    CHECK(AicSdioLoad(sdio, get_image, &b, NULL) == 0);
    sdio->Chip.power_save = 1;
    CHECK(link.Operations->Start(link.Stream) == 0);
    fake_rest(200000);
    lock();
    before = b.requests;
    unlock();
    fake_rest(1000000);
    lock();
    CHECK(b.requests == before);
    unlock();
    CHECK(send_frame(0));
    UNTIL(GET(sent_ok) == 1);
    close_device();
}

static int hammering;
static void *hammer_thread(void *unused)
{
    (void)unused;
    while (GET(hammering)) {
        ULONG capacity;
        UCHAR *data;
        PVOID s = link.Operations->Take(link.Stream, FALSE, &data, &capacity);

        if (s) {
            make_frame(data, 0);
            data[2] = 1;
            (void)link.Operations->Submit(s, 64, NULL);
        }
        (void)send_message(3);
        lock();
        b.credits = 60;
        b.next_frame = 0;
        if (b.count[1] < 20 && b.running)
            offer(1, "123456789", 9);
        unlock();
        fake_rest(20);
    }
    return NULL;
}
/* Start, stop and removal while everything else goes on. */
static void test_storm(void)
{
    for (int round = 0; round < 60; round++) {
        pthread_t threads[2];

        open_device(AIC_CHIP_D80);
        load_exchanges = 1;
        start();
        SET(hammering, 1);
        pthread_create(&threads[0], NULL, hammer_thread, NULL);
        pthread_create(&threads[1], NULL, hammer_thread, NULL);
        fake_rest((ULONG)round * 400);
        if (round % 3 == 1) {
            AicSdioGone(sdio);
        } else if (round % 3 == 2) {
            lock();
            b.gone_after = 1 + round;
            unlock();
            fake_rest(3000);
        }
        link.Operations->Stop(link.Stream);
        CHECK(failed <= 1 && (round % 3 || !failed));
        CHECK(!send_frame(0));
        SET(hammering, 0);
        pthread_join(threads[0], NULL);
        pthread_join(threads[1], NULL);
        for (ULONG i = 0; i < SDIO_SENDS; i++)
            CHECK(sdio->Sends[i].State == SdioFree);
        close_device();
    }
}

int main(void)
{
    static const UCHAR chips[] = { AIC_CHIP_D80, AIC_CHIP_8800, AIC_CHIP_DCDW, AIC_CHIP_D80X2 };

    pthread_mutex_init(&b.mutex, NULL);
    pthread_cond_init(&b.changed, NULL);
    test_find();
    test_open();
    test_load();
    for (size_t i = 0; i < sizeof(chips); i++)
        test_traffic(chips[i]);
    test_acknowledge();
    test_no_credit();
    test_cancel();
    test_held();
    test_lost_interrupt();
    test_gone();
    test_errors();
    test_submit();
    test_quiet();
    test_storm();
    plug(AIC_CHIP_D80);
    printf("sdio stream: %ld checks passed\n", checks);
    return 0;
}
