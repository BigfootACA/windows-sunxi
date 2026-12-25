/* SPDX-License-Identifier: GPL-2.0-only */
/* The boot driver on a simulated chip, see test_boot.sh. */
#define main chip_main
#include "test_chip.c"
#undef main
#include "aic_usb_transport.h"

NTSTATUS BootEnter(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous);
NTSTATUS BootLeave(WDFDEVICE device, WDF_POWER_DEVICE_STATE next);
VOID BootLook(WDFTIMER timer);
NTSTATUS BootAdd(WDFDRIVER driver, PWDFDEVICE_INIT init);
extern const unsigned long context_size;

typedef struct {
    ULONG profile;           /* registry value; ~0: none */
    ULONG wake;              /* the same, WakeOnLan; 0: none */
    USB_DEVICE_DESCRIPTOR descriptor;
    ULONG traits;
    int noise, split, slow;  /* extra messages, one per read, late answers */
    int silent;              /* no answers any more after this many */
    int missing, longer, corrupt; /* file number, from 1 */
    int empty;               /* no file in the package */
    int broken_folder;       /* this one cannot be opened, from 1 */
} setting;

static setting now;
static ULONGLONG clock_100ns;
static int opened, closed, blocks;
static UCHAR answer[64];
static ULONG answer_size;
static int late, answers, sent;

/* ---- WDK --------------------------------------------------------------- */

void *ExAllocatePool2(int flags, size_t size, ULONG tag)
{
    (void)flags;
    (void)tag;
    blocks++;
    return calloc(1, size);
}
void ExFreePool(void *p) { blocks--; free(p); }
void DbgPrintEx(int id, int level, const char *format, ...)
{
    (void)id; (void)level; (void)format;
}
ULONGLONG KeQueryInterruptTime(void) { return clock_100ns; }
void KeDelayExecutionThread(int mode, int alertable, LARGE_INTEGER *time)
{
    (void)mode; (void)alertable;
    CHECK(time->QuadPart < 0);
    clock_100ns += (ULONGLONG)-time->QuadPart;
}

/* Two directories have firmware files: the package's, and the last one of the
 * folders below \DriverData. */
enum {
    GOOD, MISSING, LONGER, SHORTER, CORRUPT, CUT /* while it is read */, BUSY,
    ONCE /* good for one look */
};
static struct { UCHAR package, folder, wanted; } store[AIC_FIRMWARE_COUNT];
static struct { file *file; UCHAR state; } current; /* the open one */
static char folders[4];
static int asked, lost; /* now.missing etc. count what is asked for */

/* The FirmwareFile events of one start or look. */
typedef struct { const char *file, *state; int status; } report;
static report reports[2 * AIC_LOAD_IMAGE_MAX], fields;
static int reported;

int trace_field(const char *name, const char *text, int number)
{
    if (strcmp(name, "file") == 0)
        fields.file = text;
    else if (strcmp(name, "state") == 0)
        fields.state = text;
    else if (strcmp(name, "status") == 0)
        fields.status = number;
    return 0;
}
void trace_event(const char *name, ...)
{
    if (strcmp(name, "FirmwareFile") != 0)
        return;
    CHECK(reported < (int)(sizeof(reports) / sizeof(reports[0])));
    CHECK(NT_SUCCESS(fields.status) == !strcmp(fields.state, "good"));
    reports[reported++] = fields;
}
static const char *state_name(int state)
{
    return state == MISSING ? "missing"
         : state == LONGER || state == SHORTER ? "wrong size"
         : state == CORRUPT ? "wrong contents"
         : state == CUT ? "not readable" : state == BUSY ? "in use" : "good";
}

static void reset_files(void)
{
    asked = 0;
    lost = -1;
    for (int i = 0; i < AIC_FIRMWARE_COUNT; i++) {
        store[i].package = now.empty ? MISSING : GOOD;
        store[i].folder = MISSING;
        store[i].wanted = 0;
    }
}
static int same(const UNICODE_STRING *name, const char *text)
{
    size_t k = 0;

    while (text[k] && name->Buffer[k] == (UCHAR)text[k])
        k++;
    return !text[k] && !name->Buffer[k];
}
NTSTATUS IoGetDriverDirectory(void *driver, int type, int flags, HANDLE *out)
{
    (void)driver; (void)type; (void)flags;
    *out = &files;
    opened++;
    return 0;
}
static NTSTATUS open_folder(HANDLE *out, OBJECT_ATTRIBUTES *attributes,
                            int disposition, int options)
{
    static const char *const names[] = {
        "\\DriverData", "ClassFun", "AIC8800", "usb"
    };
    int depth = 0;

    if (attributes->Root)
        depth = (int)((char *)attributes->Root - folders) + 1;
    CHECK(depth < 4 && same(attributes->Name, names[depth]));
    CHECK(options & FILE_DIRECTORY_FILE);
    /* The first one is a link and belongs to the system. */
    CHECK(disposition == (depth ? FILE_OPEN_IF : FILE_OPEN));
    CHECK(!(attributes->Flags & OBJ_DONT_REPARSE) == !depth);
    if (depth + 1 == now.broken_folder)
        return NT(0xC0000022);
    *out = &folders[depth];
    opened++;
    return 0;
}
NTSTATUS ZwCreateFile(HANDLE *out, int access, OBJECT_ATTRIBUTES *attributes,
                      IO_STATUS_BLOCK *io, void *size, int a, int share,
                      int disposition, int options, void *ea, int length)
{
    int package = attributes->Root == &files;

    (void)access; (void)io; (void)size; (void)a; (void)ea; (void)length;
    CHECK(share == (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE));
    CHECK(attributes->Flags & OBJ_KERNEL_HANDLE);
    if (!package && attributes->Root != &folders[3])
        return open_folder(out, attributes, disposition, options);
    CHECK(attributes->Flags & OBJ_DONT_REPARSE);
    CHECK(disposition == FILE_OPEN && (options & FILE_NON_DIRECTORY_FILE));
    for (int i = 0; i < AIC_FIRMWARE_COUNT; i++) {
        UCHAR *state = package ? &store[i].package : &store[i].folder;

        if (!same(attributes->Name, files[i].name))
            continue;
        store[i].wanted = 1;
        if (package) {
            asked++;
            if (asked == now.missing || asked == now.longer ||
                asked == now.corrupt) {
                *state = asked == now.missing ? MISSING
                       : asked == now.longer ? LONGER : CORRUPT;
                lost = i;
            }
        }
        current.file = &files[i];
        current.state = *state;
        if (*state == MISSING)
            return STATUS_OBJECT_NAME_NOT_FOUND;
        if (*state == BUSY)
            return STATUS_SHARING_VIOLATION;
        if (*state == ONCE)
            *state = MISSING;
        opened++;
        *out = &current;
        return 0;
    }
    CHECK(!"unknown file");
    return 0;
}
NTSTATUS ZwQueryInformationFile(HANDLE handle, IO_STATUS_BLOCK *io, void *out,
                                ULONG size, int kind)
{
    (void)io; (void)size; (void)kind;
    CHECK(handle == &current);
    ((FILE_STANDARD_INFORMATION *)out)->EndOfFile.QuadPart =
        (long long)current.file->size + (current.state == LONGER) -
        (current.state == SHORTER);
    return 0;
}
NTSTATUS ZwReadFile(HANDLE handle, void *event, void *apc, void *context,
                    IO_STATUS_BLOCK *io, void *out, ULONG size, void *offset,
                    void *key)
{
    (void)event; (void)apc; (void)context; (void)offset; (void)key;
    CHECK(handle == &current && size == current.file->size);
    memcpy(out, current.file->bytes, size);
    if (current.state == CORRUPT) /* only half of it has been copied yet */
        memset((UCHAR *)out + size / 2, 0, size - size / 2);
    io->Information = size - (current.state == CUT);
    return 0;
}
NTSTATUS ZwClose(HANDLE handle) { CHECK(handle); closed++; return 0; }
/* The files are synthetic: known contents have the hash of the real file. */
NTSTATUS BCryptHash(void *algorithm, void *secret, ULONG secret_size,
                    UCHAR *bytes, ULONG size, UCHAR *digest, ULONG length)
{
    (void)algorithm; (void)secret; (void)secret_size;
    CHECK(length == AIC_SHA256_SIZE);
    memset(digest, 0xee, length);
    for (int i = 0; i < AIC_FIRMWARE_COUNT; i++) {
        if (files[i].size == size && memcmp(files[i].bytes, bytes, size) == 0)
            memcpy(digest, files[i].sha256, length);
    }
    return 0;
}
/* The timer of the boot driver. */
static int armed, failed, rearm;
NTSTATUS WdfTimerCreate(WDF_TIMER_CONFIG *config, WDF_OBJECT_ATTRIBUTES *attr,
                        WDFTIMER *timer)
{
    CHECK(config->Tick == BootLook && !config->AutomaticSerialization);
    CHECK(attr->ExecutionLevel == WdfExecutionLevelPassive);
    CHECK(attr->ParentObject);
    *timer = attr->ParentObject;
    return 0;
}
void WdfTimerStart(WDFTIMER timer, long long due)
{
    CHECK(timer);
    CHECK(!armed && due == -30000000);
    armed = 1;
}
void WdfTimerStop(WDFTIMER timer, int wait)
{
    CHECK(timer && wait);
    armed = rearm; /* by a callback that was already past its check */
    rearm = 0;
}
WDFDEVICE WdfTimerGetParentObject(WDFTIMER timer) { return timer; }
void WdfDeviceSetFailed(WDFDEVICE device, int action)
{
    (void)device;
    CHECK(action == WdfDeviceFailedNoRestart);
    failed++;
}
NTSTATUS WdfDeviceOpenRegistryKey(WDFDEVICE device, int a, int b, void *c,
                                  WDFKEY *key)
{
    (void)a; (void)b; (void)c;
    *key = device;
    return 0;
}
NTSTATUS WdfRegistryQueryULong(WDFKEY key, const UNICODE_STRING *name,
                               ULONG *value)
{
    (void)key;
    if (name->Buffer[0] == 'W') {
        *value = now.wake;
        return now.wake ? 0 : STATUS_OBJECT_NAME_NOT_FOUND;
    }
    CHECK(name->Buffer[0] == 'U');
    if (now.profile == ~0u)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    *value = now.profile;
    return 0;
}
void WdfUsbTargetDeviceGetDeviceDescriptor(WDFUSBDEVICE usb,
                                           USB_DEVICE_DESCRIPTOR *out)
{
    (void)usb;
    *out = now.descriptor;
}
NTSTATUS WdfUsbTargetDeviceRetrieveInformation(WDFUSBDEVICE usb,
                                               WDF_USB_DEVICE_INFORMATION *out)
{
    (void)usb;
    out->Traits = now.traits;
    return 0;
}

/* ---- Bus --------------------------------------------------------------- */

NTSTATUS AicUsbOpen(WDFDEVICE device, USHORT product, AIC_USB *bus)
{
    (void)device; (void)product; (void)bus;
    return 0;
}
VOID AicUsbClose(AIC_USB *bus) { (void)bus; }

static void put_event(uint16_t id, const UCHAR *payload, uint16_t length)
{
    UCHAR *p = answer + answer_size;

    memset(p, 0, 16);
    p[0] = (UCHAR)(12 + length);
    p[2] = 0x11;
    put32(p + 4, id);
    memset(p + 6, 0xa5, 4); /* garbage where the ROM puts the tasks */
    p[10] = (UCHAR)length;
    memcpy(p + 16, payload, length);
    answer_size += 16u + length;
}

static void *leaving; /* this device leaves D0 at the next message */
NTSTATUS AicUsbWrite(AIC_USB *bus, BOOLEAN message, const UCHAR *frame,
                     ULONG length)
{
    static platform p = { .fault_at = -1, .bad_image = -1 };
    uint16_t request = (uint16_t)(frame[8] | frame[9] << 8);
    uint16_t size = (uint16_t)(frame[14] | frame[15] << 8), received = 0;
    uint16_t confirm;
    uint8_t reply[AIC_LOAD_REPLY_MAX];
    const UCHAR other[4] = { 1, 2, 3, 4 };

    (void)bus;
    CHECK(message && length == 16u + size && frame[2] == 0x11);
    CHECK(frame[10] == 1 && frame[11] == 0);
    CHECK(answer_size == 0);
    sent++;
    if (leaving)
        CHECK(BootLeave(leaving, 0) == 0);
    leaving = NULL;
    p.usb = aic_device_find(AIC_BUS_USB, now.descriptor.idVendor, now.descriptor.idProduct);
    /* A boot ROM starts the firmware without an answer. */
    confirm = request == AIC_DBG_START_APP_REQ &&
              p.usb->stage == AIC_STAGE_BOOT ? 0 : (uint16_t)(request + 1u);
    do_exchange(&p, request, frame + 16, size, confirm, reply, sizeof(reply),
                &received);
    if (now.silent && ++answers > now.silent)
        return 0;
    if (now.noise)
        put_event(0x7e, other, 4);
    if (confirm)
        put_event(confirm, reply, received);
    else
        answer_size = 0;
    late = now.slow;
    return 0;
}

NTSTATUS AicUsbRead(AIC_USB *bus, BOOLEAN message, UCHAR *buffer,
                    ULONG capacity, ULONG *received)
{
    ULONG size = answer_size;

    (void)bus;
    CHECK(message && capacity >= sizeof(answer));
    if (!answer_size || late) {
        late = late ? late - 1 : 0;
        clock_100ns += 15000000; /* the timeout of the transport */
        *received = 0;
        return STATUS_IO_TIMEOUT;
    }
    if (now.split) /* one message */
        size = 4u + answer[0];
    memcpy(buffer, answer, size);
    memmove(answer, answer + size, answer_size - size);
    answer_size -= size;
    *received = size;
    return 0;
}

/* ---- Tests ------------------------------------------------------------- */

static NTSTATUS enter(const scenario *s, void **device)
{
    void *context = calloc(1, context_size);
    NTSTATUS status;

    CHECK(context);
    CHECK(BootAdd(NULL, context) == 0);
    now.descriptor.idVendor = s->vendor;
    now.descriptor.idProduct = s->product;
    clock_100ns = 0;
    opened = closed = answers = sent = armed = failed = rearm = 0;
    reported = 0;
    reset_files();
    answer_size = 0;
    setup(s);
    status = BootEnter(context, 0);
    CHECK(opened == closed && blocks == 0);
    if (device)
        *device = context;
    else
        free(context);
    return status;
}

#ifndef BOOT_WITHOUT_MAIN /* test_usb_chip.c has another one */
static change expected[TRACE_MAX];
static int count; /* of them */

/* The timer fires. */
static void look(void *device)
{
    CHECK(armed);
    armed = opened = closed = reported = 0;
    BootLook(device);
    CHECK(opened == closed && blocks == 0);
}
static int loaded(void *device)
{
    return !armed && !failed && changes >= count &&
           memcmp(trace + changes - count, expected,
                  sizeof(change) * (size_t)count) == 0 &&
           BootEnter(device, 0) == STATUS_DEVICE_NOT_READY;
}
/* The last look had this one thing to say. */
static int told(int file, int state)
{
    return reported == 1 && strcmp(reports[0].file, files[file].name) == 0 &&
           strcmp(reports[0].state, state_name(state)) == 0;
}

/*
 * While a file is not there or not the right one, the device stays started, and
 * nothing is sent to the chip after the first look at it, which changes nothing
 * but the two registers that the D80X2 needs before it can be read.
 */
static void test_waiting(const scenario *s, const setting *usual)
{
    static const UCHAR bad[] = {
        LONGER, CORRUPT, SHORTER, BUSY, BUSY, CUT, MISSING
    };
    static const UCHAR kinds[] = { MISSING, LONGER, CORRUPT };
    const int before = strncmp(s->name, "D80X2", 5) == 0 ? 2 : 0;
    void *device;
    int first, wanted;

    for (int k = 1; k <= s->images; k++) {
        for (int kind = 0; kind < 3; kind++) {
            int last = kinds[kind];

            now = *usual;
            *(kind == 0 ? &now.missing : kind == 1 ? &now.longer
                                                   : &now.corrupt) = k;
            CHECK(enter(s, &device) == 0);
            CHECK(armed && !failed && changes == before && lost >= 0);
            CHECK(reported == s->images);
            for (int i = 0; i < reported; i++) {
                int here = strcmp(reports[i].file, files[lost].name) == 0;

                CHECK(strcmp(reports[i].state,
                             state_name(here ? last : GOOD)) == 0);
            }
            first = sent;
            look(device);
            CHECK(!reported);
            for (size_t i = 0; i < sizeof(bad); i++) {
                /* The one in the package is still the same. */
                int state = bad[i] == MISSING ? kinds[kind] : bad[i];

                store[lost].folder = bad[i];
                look(device);
                CHECK(armed && !failed && sent == first && changes == before);
                CHECK(state == last ? !reported : told(lost, state));
                last = state;
            }
            store[lost].folder = GOOD;
            look(device);
            CHECK(told(lost, GOOD) && loaded(device));
            free(device);
        }
        /* Gone again between the look and the load: another round. */
        now = *usual;
        now.missing = k;
        CHECK(enter(s, &device) == 0);
        store[lost].folder = ONCE;
        look(device);
        CHECK(armed && !failed && changes == 2 * before);
        store[lost].folder = GOOD;
        look(device);
        CHECK(loaded(device));
        free(device);
        /* The device leaves D0 while it waits, also while a look is ending;
         * the next start begins anew. */
        for (int i = 0; i < 2; i++) {
            now = *usual;
            now.missing = k;
            CHECK(enter(s, &device) == 0 && armed);
            rearm = i;
            CHECK(BootLeave(device, 0) == 0 && !armed);
            opened = 0;
            BootLook(device);
            CHECK(!armed && !opened);
            CHECK(BootEnter(device, 0) == 0 && armed);
            store[lost].folder = GOOD;
            look(device);
            CHECK(loaded(device));
            CHECK(BootLeave(device, 0) == 0 && !armed);
            free(device);
        }
        /* No folder: the package alone must do. */
        for (int depth = 1; depth <= 4; depth++) {
            now = *usual;
            now.broken_folder = depth;
            CHECK(enter(s, &device) == 0 && loaded(device));
            free(device);
            now.missing = k;
            CHECK(enter(s, &device) == 0 && armed);
            store[lost].folder = GOOD;
            look(device);
            CHECK(armed && !failed);
            now.broken_folder = 0;
            look(device);
            CHECK(loaded(device));
            free(device);
        }
        /* The files are there at last, but the chip has stopped answering. */
        now = *usual;
        now.missing = k;
        CHECK(enter(s, &device) == 0);
        store[lost].folder = GOOD;
        now.silent = 50;
        look(device);
        CHECK(!armed && failed == 1);
        CHECK(BootEnter(device, 0) == STATUS_DEVICE_NOT_READY);
        free(device);
        /* No answer to a question before the load (the D80X2 has several): the
         * chip is asked again up to three times, one of which may work. */
        for (int works = 0; works < 2; works++) {
            now = *usual;
            now.missing = k;
            CHECK(enter(s, &device) == 0);
            store[lost].folder = GOOD;
            for (int i = 0; i < 3; i++) {
                now.silent = 1;
                answers = before ? i & 1 : 1;
                look(device);
                CHECK(armed && !failed);
            }
            if (works)
                now.silent = 0;
            look(device);
            CHECK(works ? loaded(device) : !armed && failed == 1);
            free(device);
        }
        /* The device goes away during the load. */
        for (int i = 0; i < 2; i++) {
            now = *usual;
            now.missing = k;
            CHECK(enter(s, &device) == 0);
            store[lost].folder = GOOD;
            now.silent = i ? 50 : 1;
            leaving = device;
            look(device);
            CHECK(!armed && !failed && !leaving);
            free(device);
        }
    }
    /* No file at all; then all of them, one after the other. */
    for (int up = 0; up < 2; up++) {
        now = *usual;
        now.empty = 1;
        CHECK(enter(s, &device) == 0);
        CHECK(armed && changes == before);
        first = sent;
        wanted = 0;
        for (int i = 0; i < AIC_FIRMWARE_COUNT; i++)
            wanted += store[i].wanted;
        CHECK(wanted == s->images);
        for (int n = 0; n < AIC_FIRMWARE_COUNT; n++) {
            int i = up ? n : AIC_FIRMWARE_COUNT - 1 - n;

            store[i].folder = GOOD;
            wanted -= store[i].wanted;
            look(device);
            if (!wanted)
                break;
            CHECK(armed && sent == first && changes == before);
        }
        CHECK(loaded(device));
        free(device);
    }
}

int main(void)
{
    static const char *const names[] = {
        "D80 U02", "D80 H", "8800 U03", "D80X2 U05"
    };
    const setting usual = { .profile = 1, .traits = 4,
                            .descriptor = { .bcdUSB = 0x0200 } };
    static change woken[TRACE_MAX];
    int first;
    void *device;

    make_files();
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const scenario *s = by_name(names[i]);
        static aic_loader l;
        platform p = normal;

        setup(s);
        CHECK(run(s, &p, &l) == AIC_LOAD_OK);
        count = changes;
        memcpy(expected, trace, sizeof(expected));
        for (int variant = 0; variant < 4; variant++) {
            now = usual;
            now.noise = variant == 1 || variant == 2;
            now.split = variant == 2;
            if (variant == 3) { /* SuperSpeed */
                now.traits = 0;
                now.descriptor.bcdUSB = 0x0300;
            }
            CHECK(enter(s, &device) == 0);
            CHECK(changes == count &&
                  memcmp(trace, expected, sizeof(change) * (size_t)count) == 0);
            /* It must not be loaded twice. */
            CHECK(BootEnter(device, 0) == STATUS_DEVICE_NOT_READY);
            CHECK(changes == count);
            free(device);
        }
        /* Wake-on-WLAN: only the AIC8800D80 has something to set. */
        wake = 1;
        setup(s);
        CHECK(run(s, &p, &l) == AIC_LOAD_OK);
        wake = 0;
        now = usual;
        now.wake = 1;
        CHECK(changes == count + (strncmp(s->name, "D80 ", 4) == 0 ? 2 : 0));
        first = changes;
        memcpy(woken, trace, sizeof(woken));
        CHECK(enter(s, NULL) == 0 && changes == first &&
              memcmp(trace, woken, sizeof(change) * (size_t)first) == 0);
        test_waiting(s, &usual);
        now = usual;
        now.silent = 50;
        CHECK(enter(s, &device) == STATUS_IO_TIMEOUT);
        CHECK(clock_100ns <= 80000000);
        CHECK(BootEnter(device, 0) == STATUS_DEVICE_NOT_READY);
        free(device);
        now = usual;
        now.traits = 0; /* full speed */
        CHECK(enter(s, NULL) == STATUS_NOT_SUPPORTED && !changes);
        now = usual;
        now.profile = 2;
        CHECK(enter(s, NULL) == STATUS_NOT_SUPPORTED && !changes);
        now.profile = 0;
        CHECK(enter(s, NULL) == 0 && !changes && !opened);
        now.profile = ~0u;
        CHECK(enter(s, NULL) == 0 && !changes && !opened);
    }
    /* A late answer is waited for, up to the vendor's limit. */
    now = usual;
    now.slow = 2;
    CHECK(enter(by_name("D80 U01"), NULL) == STATUS_NOT_SUPPORTED);
    CHECK(clock_100ns == 30000000);
    now.slow = 3;
    CHECK(enter(by_name("D80 U01"), NULL) == STATUS_IO_TIMEOUT);
    /* These run already, or are not loaded by the boot driver. */
    now = usual;
    CHECK(enter(by_name("D81"), NULL) == STATUS_NOT_SUPPORTED && !changes);
    CHECK(enter(by_name("DC U02"), NULL) == STATUS_NOT_SUPPORTED && !changes);
    for (int i = 0; i < AIC_FIRMWARE_COUNT; i++)
        free(files[i].bytes);
    printf("boot driver: %d checks passed\n", checks);
    return 0;
}
#endif
