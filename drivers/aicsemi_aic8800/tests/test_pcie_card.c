/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host test of bus/pcie_kmdf.c: one thread, in which other processors come in
 * at chosen places. The chip is aic_pcie.h with nothing behind it; the real
 * aic_pcie.c is what test_pcie.c tests.
 */
#include "../bus/pcie_kmdf.c"
#include <stdio.h>

static long checks;
#define CHECK(x) do { checks++; if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

/* ---- Windows ------------------------------------------------------------ */

const int GUID_BUS_INTERFACE_STANDARD = 1;
typedef struct { UCHAR *bytes; ULONGLONG address; } common;
static struct {
    int pools, references, maps, enablers, buffers, fail_at, step;
    ULONGLONG now; /* 100 ns */
    ULONGLONG next_address;
    int lock_depth, in_dpc, timers_set;
    KTIMER *timer;
    KDPC *dpc;
    WDFINTERRUPT interrupt;
    EVT_WDF_INTERRUPT_ISR *isr;
} os;
static ULONG registers[1024];
static AIC_PCI *pci;
static AIC_BUS_LINK link_;

static int fails(void) { return ++os.step == os.fail_at; }

void fake_passive(void) { CHECK(!os.lock_depth && !os.in_dpc); }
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
static PVOID held; /* somebody else's send buffer, given back while Stop waits */
void ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r)
{
    CHECK(!os.lock_depth);
    if (held) {
        PVOID send = held;

        held = NULL;
        r->down = 1;
        CHECK(!link_.Operations->Take(pci, FALSE, NULL, NULL));
        link_.Operations->Give(send);
    }
    CHECK(!r->users); /* otherwise this would wait for ever */
    r->down = 1;
}
void KeAcquireSpinLock(KSPIN_LOCK *l, KIRQL *irql)
{
    CHECK(!l->held);
    l->held = 1;
    *irql = 0;
    os.lock_depth++;
}
void KeReleaseSpinLock(KSPIN_LOCK *l, KIRQL irql)
{
    (void)irql;
    CHECK(l->held);
    l->held = 0;
    os.lock_depth--;
}
BOOLEAN KeInsertQueueDpc(KDPC *d, PVOID a, PVOID b)
{
    CHECK(!a && !b);
    os.dpc = d;
    if (d->queued)
        return FALSE;
    return d->queued = TRUE;
}
static int run_dpc(void)
{
    if (!os.dpc || !os.dpc->queued)
        return 0;
    os.dpc->queued = 0;
    os.in_dpc++;
    os.dpc->routine(os.dpc, os.dpc->context, NULL, NULL);
    os.in_dpc--;
    return 1;
}
static void settle(void)
{
    for (int i = 0; run_dpc(); i++)
        CHECK(i < 100);
}
void KeFlushQueuedDpcs(void) { fake_passive(); settle(); }
BOOLEAN KeSetTimer(KTIMER *t, LARGE_INTEGER due, KDPC *d)
{
    CHECK(due.QuadPart < 0);
    t->dpc = d;
    t->due = os.now + (ULONGLONG)-due.QuadPart;
    os.timer = t;
    os.timers_set++;
    return FALSE;
}
BOOLEAN KeCancelTimer(KTIMER *t) { t->dpc = NULL; return TRUE; }
/* Time passes; the timer fires when it is due. */
static void pass(ULONG us)
{
    os.now += us * 10ull;
    if (os.timer && os.timer->dpc && os.now >= os.timer->due) {
        KDPC *d = os.timer->dpc;

        os.timer->dpc = NULL;
        KeInsertQueueDpc(d, NULL, NULL);
    }
    settle();
}
ULONGLONG KeQueryInterruptTime(void) { return os.now; }
LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *frequency)
{
    frequency->QuadPart = 10000000;
    return (LARGE_INTEGER){ .QuadPart = (LONGLONG)os.now };
}
void KeStallExecutionProcessor(ULONG us) { CHECK(us < 100); os.now += us * 10; }
NTSTATUS KeDelayExecutionThread(int mode, BOOLEAN alertable, LARGE_INTEGER *interval)
{
    fake_passive();
    CHECK(mode == KernelMode && !alertable && interval->QuadPart < 0);
    os.now += (ULONGLONG)-interval->QuadPart;
    return 0;
}
void *ExAllocatePool2(int flags, size_t size, ULONG tag)
{
    CHECK(flags == POOL_FLAG_NON_PAGED && tag == PCI_TAG);
    if (fails())
        return NULL;
    os.pools++;
    return calloc(1, size);
}
void ExFreePoolWithTag(void *p, ULONG tag) { (void)tag; os.pools--; free(p); }

static UCHAR config_space[4096];
static void dereference(PVOID c) { CHECK(c == &os); os.references--; }
static ULONG get_config(PVOID c, ULONG space, PVOID p, ULONG at, ULONG n)
{
    CHECK(c == &os && !space && at + n <= 4096);
    memcpy(p, config_space + at, n);
    return n;
}
static ULONG set_config(PVOID c, ULONG space, PVOID p, ULONG at, ULONG n)
{
    CHECK(c == &os && !space && at + n <= 4096);
    memcpy(config_space + at, p, n);
    return n;
}
NTSTATUS WdfFdoQueryForInterface(WDFDEVICE d, const int *guid, PINTERFACE i, USHORT size, USHORT version, PVOID data)
{
    CHECK(d && guid == &GUID_BUS_INTERFACE_STANDARD && version == 1 && !data);
    CHECK(size == sizeof(BUS_INTERFACE_STANDARD));
    if (fails())
        return STATUS_NOT_SUPPORTED;
    os.references++;
    *(BUS_INTERFACE_STANDARD *)i = (BUS_INTERFACE_STANDARD){ size, version, &os, NULL, dereference, set_config, get_config };
    return 0;
}
ULONG READ_REGISTER_ULONG(volatile ULONG *r) { return *r; }
void WRITE_REGISTER_ULONG(volatile ULONG *r, ULONG v) { *r = v; }
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS a, SIZE_T size, ULONG protect)
{
    CHECK(a.QuadPart && size && protect == (PAGE_READWRITE | PAGE_NOCACHE));
    if (fails())
        return NULL;
    os.maps++;
    return registers;
}
void MmUnmapIoSpace(PVOID p, SIZE_T size) { CHECK(p == registers && size); os.maps--; }
NTSTATUS WdfInterruptCreate(WDFDEVICE d, WDF_INTERRUPT_CONFIG *c, WDF_OBJECT_ATTRIBUTES *a, WDFINTERRUPT *i)
{
    CHECK(d && c->isr && c->InterruptRaw && c->InterruptTranslated);
    if (fails())
        return STATUS_INSUFFICIENT_RESOURCES;
    /* One for each PrepareHardware; the framework deletes it. */
    if (os.interrupt) {
        free(os.interrupt->context);
        free(os.interrupt);
    }
    os.interrupt = *i = calloc(1, sizeof(**i));
    (*i)->context = calloc(1, a->size);
    os.isr = c->isr;
    return 0;
}
NTSTATUS WdfDmaEnablerCreate(WDFDEVICE d, WDF_DMA_ENABLER_CONFIG *c, WDF_OBJECT_ATTRIBUTES *a, WDFDMAENABLER *e)
{
    CHECK(d && !a && c->profile == WdfDmaProfileScatterGather);
    if (fails())
        return STATUS_INSUFFICIENT_RESOURCES;
    os.enablers++;
    *e = &os.enablers;
    return 0;
}
NTSTATUS WdfCommonBufferCreate(WDFDMAENABLER e, size_t size, WDF_OBJECT_ATTRIBUTES *a, WDFCOMMONBUFFER *b)
{
    common *c;

    CHECK(e == &os.enablers && !a);
    if (fails())
        return STATUS_INSUFFICIENT_RESOURCES;
    c = malloc(sizeof(*c));
    c->bytes = malloc(size); /* not zeroed */
    memset(c->bytes, 0xa5, size);
    c->address = os.next_address;
    os.next_address += size + 0x10010; /* not aligned either */
    os.buffers++;
    *b = c;
    return 0;
}
PHYSICAL_ADDRESS WdfCommonBufferGetAlignedLogicalAddress(WDFCOMMONBUFFER b)
{
    return (PHYSICAL_ADDRESS){ .QuadPart = (LONGLONG)((common *)b)->address };
}
PVOID WdfCommonBufferGetAlignedVirtualAddress(WDFCOMMONBUFFER b) { return ((common *)b)->bytes; }
void WdfObjectDelete(void *object)
{
    if (object == &os.enablers) {
        CHECK(!os.buffers);
        os.enablers--;
    } else {
        free(((common *)object)->bytes);
        free(object);
        os.buffers--;
    }
}

/* ---- The chip ------------------------------------------------------------ */

enum { SLOTS = 40 };
static const aic_tx_layout fake_layout = { .size = 44 };
static struct {
    int opened, dead, inits, opens, closes, ready;
    int close_gone;          /* what aic_pcie_close() was told */
    ULONG interrupts;        /* pending reasons */
    int storm;               /* how often the reason comes back */
    int frames[2];           /* waiting: data, messages */
    ULONG outstanding, done, next, oldest;
    int mails;
    UCHAR last_mail;
    aic_pcie_status open_status;
    aic_load_status load_status;
    int load_callback;
    int receiving;           /* nobody else may be in there */
    void (*meanwhile)(void); /* runs once inside aic_pcie_receive() */
} chip;

aic_pcie_status aic_pcie_init(aic_pcie *p, const aic_pcie_ops *ops, void *context, aic_tx_bus bus, const uint32_t size[AIC_PCIE_BARS])
{
    aic_pcie_buffer b;

    CHECK(bus == AIC_TX_PCIE_X2 && size[0] == 4096 && !size[1] && !size[2]);
    p->ops = ops;
    p->context = context;
    p->layout = &fake_layout;
    chip.inits++;
    /* As many and as large as the real ones. */
    for (int i = 0; i < 700; i++) {
        const ULONG n = i < 255 ? 2048 : i < 351 ? 1036 : 1 + (ULONG)i % 1024;

        if (ops->allocate(context, n, &b))
            return AIC_PCIE_NO_MEMORY;
        CHECK(b.address % 64 == 0);
        for (ULONG k = 0; k < n; k++)
            if (b.bytes[k])
                CHECK(!"buffer is not zeroed, or used twice");
        memset(b.bytes, 1, n);
    }
    CHECK(ops->allocate(context, PCI_CHUNK, &b));
    ops->write(context, 0, 0x40, 77);
    CHECK(registers[16] == 77 && ops->read(context, 0, 0x40) == 77);
    ops->config_write(context, 0x900, 0x12345678);
    CHECK(ops->config_read(context, 0x900) == 0x12345678);
    return AIC_PCIE_OK;
}
aic_pcie_status aic_pcie_open(aic_pcie *p)
{
    CHECK(!chip.opened);
    p->gone = chip.dead ? 1 : 0;
    p->ops->delay(p->context, 20);
    p->ops->delay(p->context, 20000);
    chip.opens++;
    chip.opened = 1;
    chip.outstanding = chip.done = chip.next = chip.oldest = 0;
    chip.frames[0] = chip.frames[1] = 0;
    chip.interrupts = 0;
    return chip.dead ? AIC_PCIE_LOST : chip.open_status;
}
void aic_pcie_close(aic_pcie *p)
{
    CHECK(chip.opened && !os.lock_depth && !os.in_dpc);
    chip.opened = chip.ready = 0;
    chip.close_gone = p->gone;
    chip.closes++;
}
void aic_load_init(aic_loader *l, const aic_load_ops *ops, void *context, const aic_device_id *id)
{
    memset(l, 0, sizeof(*l));
    l->ops = ops;
    l->context = context;
    CHECK(id->chip == AIC_CHIP_D80X2);
}
aic_load_status aic_load(aic_loader *l)
{
    const uint8_t *bytes;
    uint8_t hash[AIC_SHA256_SIZE];
    uint32_t size;

    CHECK(*(aic_pcie **)l->context == &pci->Chip && l->subsystem_vendor == 0x1234);
    l->ops->delay(l->context, 10);
    l->callback_status = l->ops->image(l->context, NULL, &bytes, &size, hash);
    if (l->callback_status)
        return AIC_LOAD_BUS;
    l->callback_status = chip.load_callback;
    chip.ready = chip.load_status == AIC_LOAD_OK;
    return chip.load_status;
}
int aic_pcie_load_send(void *c, uint16_t r, const uint8_t *p, uint16_t n) { (void)c; (void)r; (void)p; return n; }
int aic_pcie_load_receive(void *c, uint16_t *i, uint8_t *p, uint16_t n, uint16_t *r) { (void)c; (void)i; (void)p; (void)r; return n; }

uint32_t aic_pcie_interrupt(const aic_pcie *p)
{
    const ULONG reasons = chip.interrupts;

    CHECK(p == &pci->Chip);
    if (chip.dead)
        return AIC_PCIE_GONE;
    if (chip.storm)
        chip.storm--;
    else
        chip.interrupts = 0;
    return reasons;
}
int aic_pcie_receive(aic_pcie *p, unsigned limit)
{
    static UCHAR frame[64];

    CHECK(chip.opened && !os.lock_depth && !chip.receiving++);
    if (chip.meanwhile) {
        void (*run)(void) = chip.meanwhile;

        chip.meanwhile = NULL;
        run();
    }
    for (int message = 1; message >= 0; message--) {
        for (unsigned i = 0; i < limit && chip.frames[message]; i++) {
            chip.frames[message]--;
            frame[0]++;
            (message ? p->ops->message : p->ops->data)(p->context, frame, sizeof(frame));
        }
    }
    chip.receiving--;
    if (chip.dead) {
        p->gone = 1;
        return -1;
    }
    return chip.frames[0] || chip.frames[1];
}
int aic_pcie_message_size(const uint8_t *frame, uint32_t length)
{
    return frame[0] == 0xbd ? -1 : (int)length - 16;
}
int aic_pcie_transmit(aic_pcie *p, uint8_t *frame, uint32_t address, uint32_t length)
{
    CHECK(os.lock_depth && chip.ready && length > 44 && frame && address % 64 == 0);
    if (p->gone || chip.outstanding == SLOTS)
        return -1;
    chip.outstanding++;
    chip.next = (chip.next + 1) % SLOTS;
    return (int)((chip.next + SLOTS - 1) % SLOTS);
}
int aic_pcie_transmitted(aic_pcie *p)
{
    CHECK(os.lock_depth);
    if (p->gone || !chip.done)
        return -1;
    chip.done--;
    chip.outstanding--;
    chip.oldest = (chip.oldest + 1) % SLOTS;
    return (int)((chip.oldest + SLOTS - 1) % SLOTS);
}
aic_pcie_status aic_pcie_send_message(aic_pcie *p, const uint8_t *frame, uint32_t length)
{
    CHECK(os.lock_depth && chip.ready && length);
    if (p->gone)
        return AIC_PCIE_LOST;
    chip.mails++;
    chip.last_mail = frame[1];
    return AIC_PCIE_OK;
}

/* ---- The owner ----------------------------------------------------------- */

static int received[2], failed, sent, cancelled, send_again;
static NTSTATUS failure;
static ULONGLONG sent_mask;
static void on_received(PVOID owner, BOOLEAN message, const UCHAR *data, ULONG length)
{
    CHECK(owner == &os && !os.lock_depth && data && length == 64 && !failed);
    received[message]++;
}
static void on_failed(PVOID owner, NTSTATUS status)
{
    CHECK(owner == &os && !os.lock_depth && !failed++);
    failure = status;
}
static void on_sent(PVOID owner, PVOID context, NTSTATUS status)
{
    UCHAR *data;
    ULONG n;

    CHECK(owner == &os && !os.lock_depth);
    CHECK(status == 0 || status == STATUS_CANCELLED);
    sent += status == 0;
    cancelled += status != 0;
    if (context) { /* each of them once */
        const ULONGLONG bit = 1ull << ((uintptr_t)context - 1);

        CHECK(!(sent_mask & bit));
        sent_mask |= bit;
    }
    if (send_again && status == 0) { /* its buffer is free, and wiped */
        PVOID s = link_.Operations->Take(pci, FALSE, &data, &n);

        send_again--;
        CHECK(s && !data[0] && n == 2048);
        link_.Operations->Give(s);
    }
}
static const AIC_STREAM_EVENTS events = { on_received, on_failed, on_sent };

static NTSTATUS image_status;
static int get_image(void *context, const aic_firmware *f, const uint8_t **bytes, uint32_t *size, uint8_t hash[AIC_SHA256_SIZE])
{
    (void)f; (void)bytes; (void)size; (void)hash;
    CHECK(context == &chip);
    return image_status;
}

static const aic_device_id id = { .bus = AIC_BUS_PCIE, .chip = AIC_CHIP_D80X2 };
static NTSTATUS open_card(void)
{
    resource_list list = { .count = 4 }; /* the first is of a type to ignore */

    list.d[1] = (CM_PARTIAL_RESOURCE_DESCRIPTOR){ CmResourceTypeMemory, 0, { { { .QuadPart = 0x60000000 }, 4096 } } };
    list.d[2] = list.d[3] = (CM_PARTIAL_RESOURCE_DESCRIPTOR){ .Type = CmResourceTypeInterrupt, .Flags = CM_RESOURCE_INTERRUPT_MESSAGE };
    return AicPciOpen(&os, &list, &list, &id, &pci);
}
static void check_empty(void)
{
    CHECK(!os.pools && !os.references && !os.maps && !os.enablers && !os.buffers);
}
static void reset(void)
{
    WDFINTERRUPT interrupt = os.interrupt;

    check_empty();
    memset(&os, 0, sizeof(os));
    os.interrupt = interrupt;
    os.next_address = 0x90000010;
    os.now = 1000;
    memset(&chip, 0, sizeof(chip));
    memset(config_space, 0, sizeof(config_space));
    config_space[0x2c] = 0x34;
    config_space[0x2d] = 0x12;
    received[0] = received[1] = failed = sent = cancelled = send_again = 0;
    sent_mask = 0;
    image_status = 0;
}
static void start(void)
{
    aic_loader loader;

    CHECK(link_.Operations->Start(pci) == STATUS_DEVICE_NOT_READY);
    CHECK(AicPciLoad(pci, get_image, &chip, &loader) == 0 && !loader.context);
    CHECK(link_.Operations->Start(pci) == 0);
    settle();
}
static void begin(void)
{
    reset();
    CHECK(open_card() == 0);
    CHECK(AicBusCreatePci(pci, &events, &os, &link_) == 0);
    CHECK(AicBusCreatePci(pci, &events, &os, &link_) != 0 && !link_.Operations);
    pci->Created = FALSE;
    CHECK(AicBusCreatePci(pci, &events, &os, &link_) == 0);
    CHECK(link_.Layout == AIC_TX_PCIE_X2 && link_.DataSplit == AIC_SPLIT_SINGLE && link_.DataSends == 32);
    start();
}
static void end(void)
{
    link_.Operations->Delete(pci);
    CHECK(!chip.opened);
    AicPciClose(pci);
    pci = NULL;
    os.dpc = NULL;
    check_empty();
}
static void interrupt(ULONG reasons)
{
    chip.interrupts |= reasons;
    CHECK(os.isr(os.interrupt, 0));
}
static NTSTATUS send_data(ULONG length)
{
    static UCHAR data[4096] = { 5 };

    return link_.Operations->Send(pci, FALSE, data, length);
}
static NTSTATUS send_message(UCHAR number)
{
    UCHAR data[64] = { 0, number };

    return link_.Operations->Send(pci, TRUE, data, sizeof(data));
}

/* ---- Tests --------------------------------------------------------------- */

static void test_open(void)
{
    int steps;

    reset();
    CHECK(AicPciOpen(&os, NULL, NULL, NULL, &pci) == STATUS_NOT_SUPPORTED);
    CHECK(open_card() == 0 && !chip.opened);
    steps = os.step;
    AicPciClose(pci);
    AicPciClose(NULL);
    for (int i = 1; i <= steps; i++) {
        reset();
        os.fail_at = i;
        CHECK(open_card() != 0 && !pci);
        check_empty();
    }
    /* A buffer that the chip cannot address. */
    reset();
    os.next_address = 0xfffff000;
    CHECK(open_card() == STATUS_INSUFFICIENT_RESOURCES);
    reset();
    os.next_address = 0x100000000;
    CHECK(open_card() == STATUS_INSUFFICIENT_RESOURCES);
}

static void test_load(void)
{
    static const struct { aic_load_status load; int callback; NTSTATUS status; } t[] = {
        { AIC_LOAD_BUS, AIC_PCIE_DMA, STATUS_ADAPTER_HARDWARE_ERROR },
        { AIC_LOAD_BUS, AIC_PCIE_NOT_READY, STATUS_IO_TIMEOUT },
        { AIC_LOAD_BUS, 0, STATUS_UNSUCCESSFUL },
        { AIC_LOAD_FIRMWARE, 0, STATUS_INVALID_IMAGE_HASH },
        { AIC_LOAD_UNSUPPORTED, 0, STATUS_NOT_SUPPORTED },
    };

    reset();
    CHECK(open_card() == 0);
    CHECK(AicBusCreatePci(pci, &events, &os, &link_) == 0);
    for (size_t i = 0; i < sizeof(t) / sizeof(*t); i++) {
        chip.load_status = t[i].load;
        chip.load_callback = t[i].callback;
        CHECK(AicPciLoad(pci, get_image, &chip, NULL) == t[i].status);
        CHECK(!chip.opened && os.pools == 1);
        CHECK(link_.Operations->Start(pci) == STATUS_DEVICE_NOT_READY);
    }
    chip.load_status = AIC_LOAD_OK;
    chip.load_callback = 0;
    image_status = STATUS_CANCELLED;
    CHECK(AicPciLoad(pci, get_image, &chip, NULL) == STATUS_CANCELLED);
    image_status = 0;
    chip.open_status = AIC_PCIE_WINDOW;
    CHECK(AicPciLoad(pci, get_image, &chip, NULL) == STATUS_DEVICE_CONFIGURATION_ERROR);
    chip.open_status = AIC_PCIE_OK;
    /* Loaded but never started, and loaded twice. */
    CHECK(AicPciLoad(pci, get_image, &chip, NULL) == 0 && chip.opened);
    link_.Operations->Stop(pci);
    CHECK(!chip.opened);
    start();
    CHECK(AicPciLoad(pci, get_image, &chip, NULL) == STATUS_INVALID_DEVICE_STATE);
    CHECK(link_.Operations->Start(pci) == STATUS_INVALID_DEVICE_STATE);
    link_.Operations->Stop(pci);
    chip.dead = 1;
    CHECK(AicPciLoad(pci, get_image, &chip, NULL) == STATUS_DEVICE_NOT_CONNECTED);
    CHECK(chip.close_gone);
    chip.dead = 0;
    CHECK(AicPciLoad(pci, get_image, &chip, NULL) == STATUS_DEVICE_NOT_CONNECTED);
    CHECK(!failed);
    end();
}

static void another_dpc(void)
{
    /* A second processor: it must not get in, but its work must be done. */
    chip.frames[0] += 3;
    interrupt(AIC_PCIE_IRQ_RECEIVED);
    settle();
    CHECK(received[0] == 0);
}

static void test_receive(void)
{
    AIC_PIPE_HEALTH h;

    begin();
    chip.frames[0] = 1000;
    chip.frames[1] = 70;
    interrupt(AIC_PCIE_IRQ_RECEIVED | AIC_PCIE_IRQ_MESSAGE);
    CHECK(received[0] == 0);
    CHECK(run_dpc() && received[0] == PCI_RECEIVE_LIMIT && received[1] == 64);
    settle();
    CHECK(received[0] == 1000 && received[1] == 70);
    link_.Operations->Health(pci, FALSE, &h);
    CHECK(h.Received == 1000 && h.Receives == 255 && !h.Sends && !h.ReceivedAge);
    /* No interrupt, but the timer looks. */
    chip.frames[0] = 1;
    pass(100000);
    CHECK(received[0] == 1000);
    pass(150000);
    CHECK(received[0] == 1001);
    chip.frames[0] = 1;
    pass(250000);
    CHECK(received[0] == 1002);
    pass(20000);
    link_.Operations->Health(pci, FALSE, &h);
    CHECK(h.ReceivedAge == 20);

    received[0] = 0;
    chip.meanwhile = another_dpc;
    interrupt(AIC_PCIE_IRQ_RECEIVED);
    CHECK(run_dpc());
    CHECK(received[0] == 3);
    settle();

    /* An interrupt that does not go away does not keep the processor. */
    chip.storm = 1000;
    interrupt(AIC_PCIE_IRQ_RECEIVED);
    CHECK(chip.storm > 900);
    chip.storm = 0;
    settle();
    /* Somebody else's; a line that is shared is not claimed. */
    chip.interrupts = 0;
    CHECK(os.isr(os.interrupt, 0) && !os.dpc->queued);
    PciInterrupt(os.interrupt)->MessageSignaled = FALSE;
    CHECK(!os.isr(os.interrupt, 0));
    chip.interrupts = 1;
    CHECK(os.isr(os.interrupt, 0));
    settle();
    CHECK(!failed);
    end();
    CHECK(!failed && !cancelled);
}

static void test_send(void)
{
    AIC_PIPE_HEALTH h;
    PVOID s[33];
    UCHAR *data;
    ULONG n;

    begin();
    CHECK(send_data(44) == STATUS_INVALID_PARAMETER && send_data(0) == STATUS_INVALID_PARAMETER);
    CHECK(send_data(2049) == STATUS_INVALID_PARAMETER && send_data(2048) == 0);
    for (int i = 1; i < 32; i++)
        CHECK(send_data(45 + (ULONG)i) == 0);
    CHECK(send_data(100) == STATUS_DEVICE_BUSY && chip.outstanding == 32);
    pass(5000);
    link_.Operations->Health(pci, FALSE, &h);
    CHECK(h.Sends == 32 && h.SendAge == 5 && !sent);
    chip.done = 10;
    send_again = 3;
    interrupt(AIC_PCIE_IRQ_SENT);
    settle();
    CHECK(sent == 10 && !send_again);
    link_.Operations->Health(pci, FALSE, &h);
    CHECK(h.Sends == 22);
    chip.done = 22;
    pass(250000);
    CHECK(sent == 32);

    /* Take, and all ways to give back. */
    for (int i = 0; i < 32; i++)
        CHECK((s[i] = link_.Operations->Take(pci, FALSE, &data, &n)) && n == 2048);
    CHECK(!link_.Operations->Take(pci, FALSE, &data, &n));
    for (int i = 0; i < 31; i++)
        link_.Operations->Give(s[i]);
    CHECK(link_.Operations->Submit(s[31], 3000, (PVOID)1) == STATUS_INVALID_PARAMETER);
    for (uintptr_t i = 1; i <= 32; i++) {
        s[0] = link_.Operations->Take(pci, FALSE, &data, &n);
        CHECK(s[0] && !data[0] && !data[2047]);
        memset(data, 0xff, n);
        CHECK(link_.Operations->Submit(s[0], 2048, (PVOID)i) == 0);
    }
    chip.done = 5;
    sent = 0;
    interrupt(AIC_PCIE_IRQ_SENT);
    settle();
    CHECK(sent == 5 && sent_mask == 31);
    /* The rest is cancelled, each once, after the chip has been halted. */
    link_.Operations->Stop(pci);
    CHECK(sent == 5 && cancelled == 27 && sent_mask == 0xffffffff);
    link_.Operations->Stop(pci);
    CHECK(cancelled == 27 && send_data(100) == STATUS_DEVICE_NOT_CONNECTED);
    CHECK(!os.timer->dpc);
    pass(1000000);

    /* Again, and Stop while somebody holds a buffer. */
    start();
    CHECK(send_data(100) == 0);
    held = link_.Operations->Take(pci, FALSE, &data, &n);
    CHECK(held);
    link_.Operations->Stop(pci);
    CHECK(!held && cancelled == 28);
    end();
}

static void test_messages(void)
{
    UCHAR bad[64] = { 0xbd };

    begin();
    CHECK(link_.Operations->Send(pci, TRUE, bad, 64) == STATUS_INVALID_PARAMETER);
    CHECK(link_.Operations->Send(pci, TRUE, bad, 517) == STATUS_INVALID_PARAMETER);
    /* The first goes at once, the others one by one. */
    for (UCHAR i = 0; i < 9; i++)
        CHECK(send_message(i) == 0);
    CHECK(send_message(9) == STATUS_DEVICE_BUSY);
    CHECK(chip.mails == 1 && sent == 1);
    pass(500);
    CHECK(chip.mails == 1);
    pass(500);
    CHECK(chip.mails == 2 && chip.last_mail == 1 && sent == 2);
    pass(1000);
    CHECK(chip.mails == 3 && chip.last_mail == 2);
    /* Something came from the firmware: the mailbox is free earlier. */
    chip.frames[1] = 1;
    interrupt(AIC_PCIE_IRQ_MESSAGE);
    settle();
    CHECK(chip.mails == 4 && chip.last_mail == 3);
    chip.frames[0] = 1; /* data does not count */
    interrupt(AIC_PCIE_IRQ_RECEIVED);
    settle();
    CHECK(chip.mails == 4);
    link_.Operations->Stop(pci);
    CHECK(sent == 4 && cancelled == 5 && chip.mails == 4);
    /* Nothing of the old queue is left. */
    start();
    CHECK(send_message(77) == 0 && chip.mails == 5 && chip.last_mail == 77);
    for (UCHAR i = 0; i < 50; i++) {
        CHECK(send_message(i) == 0);
        pass(1000);
        CHECK(chip.last_mail == i);
    }
    CHECK(!failed);
    end();
}

static void go_away(void) { chip.dead = 1; }
static void remove_it(void) { AicPciGone(pci); }

static void test_failure(void)
{
    for (int kind = 0; kind < 7; kind++) {
        PVOID s;
        UCHAR *data;
        ULONG n;

        begin();
        CHECK(send_data(100) == 0 && send_message(1) == 0 && send_message(2) == 0);
        s = link_.Operations->Take(pci, FALSE, &data, &n);
        chip.frames[0] = 200;
        if (kind == 0) {
            interrupt(AIC_PCIE_IRQ_ERROR);
        } else if (kind == 1) { /* seen by the interrupt routine */
            chip.dead = 1;
            CHECK(os.isr(os.interrupt, 0));
        } else if (kind == 2) { /* by the timer */
            chip.dead = 1;
            pass(250000);
        } else if (kind == 3) { /* while it receives */
            chip.meanwhile = go_away;
            interrupt(AIC_PCIE_IRQ_RECEIVED);
        } else if (kind == 4) { /* removed while it receives */
            chip.meanwhile = remove_it;
            interrupt(AIC_PCIE_IRQ_RECEIVED);
        } else if (kind == 5) {
            AicPciGone(pci);
        } else { /* both at once */
            chip.dead = 1;
            CHECK(os.isr(os.interrupt, 0));
            AicPciGone(pci);
        }
        settle();
        CHECK(failed == 1);
        CHECK(failure == (kind ? STATUS_DEVICE_NOT_CONNECTED : STATUS_DEVICE_HARDWARE_ERROR));
        /* Nothing more happens, and nothing is accepted. */
        received[0] = 0;
        interrupt(AIC_PCIE_IRQ_RECEIVED);
        settle();
        pass(1000000);
        AicPciGone(pci);
        CHECK(failed == 1 && !received[0]);
        CHECK(link_.Operations->Submit(s, 100, NULL) == STATUS_DEVICE_NOT_CONNECTED);
        CHECK(send_data(100) == STATUS_DEVICE_NOT_CONNECTED);
        CHECK(send_message(3) == STATUS_DEVICE_NOT_CONNECTED);
        link_.Operations->Stop(pci);
        CHECK(sent == 1 && cancelled == 2);
        CHECK(chip.close_gone); /* its registers are not touched */
        failed = 0;
        AicPciGone(pci);
        CHECK(!failed); /* not running */
        CHECK(AicPciLoad(pci, get_image, &chip, NULL) == STATUS_DEVICE_NOT_CONNECTED);
        end();
    }
    /* After an error of the firmware, a new start works. */
    begin();
    interrupt(AIC_PCIE_IRQ_ERROR);
    settle();
    CHECK(failed == 1);
    link_.Operations->Stop(pci);
    failed = 0;
    start();
    chip.frames[0] = 2;
    interrupt(AIC_PCIE_IRQ_RECEIVED);
    settle();
    CHECK(received[0] == 2 && !failed);
    interrupt(AIC_PCIE_IRQ_ERROR);
    settle();
    CHECK(failed == 1);
    end();
}

int main(void)
{
    test_open();
    test_load();
    test_receive();
    test_send();
    test_messages();
    test_failure();
    free(os.interrupt->context);
    free(os.interrupt);
    printf("pcie card: %ld checks passed\n", checks);
    return 0;
}
