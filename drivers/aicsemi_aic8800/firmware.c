/* SPDX-License-Identifier: GPL-2.0-only */
// The firmware files, and the callbacks of chip/aic_load.h for USB. What is
// loaded depends on the chip alone: no path, address or data comes from user
// mode, and a file only counts when it has the SHA-256 of the chip table.
#include "firmware.h"
#include <bcrypt.h>

typedef struct {
    AIC_USB *Bus;
    ULONGLONG Deadline, ReplyDeadline;
    AIC_FIRMWARE_SET Files;
    ULONG Size, At; // unread messages in Buffer
    BOOLEAN Message; // which IN pipe to read
    UCHAR Buffer[4096];
} USB_LOAD;

static int LoadSend(void *context, uint16_t request, const uint8_t *payload, uint16_t length)
{
    USB_LOAD *load = context;
    ULONGLONG now = KeQueryInterruptTime();
    NTSTATUS status;
    if (now >= load->Deadline) return STATUS_IO_TIMEOUT;
    status = AicUsbCommand(load->Bus,request,1,payload,length);
    load->ReplyDeadline = KeQueryInterruptTime() + 10000ULL * AIC_LOAD_REPLY_MS;
    return NT_SUCCESS(status) ? 0 : status;
}

static int LoadReceive(void *context, uint16_t *id, uint8_t *payload, uint16_t capacity, uint16_t *received)
{
    USB_LOAD *load = context;
    for (;;) {
        NTSTATUS status;
        while (load->At < load->Size) {
            AIC_EVENT event;
            ULONG used = 0;
            status = AicParseEvent(load->Buffer + load->At,load->Size - load->At,&event,&used);
            if (status == STATUS_NOT_SUPPORTED) break; // not a message
            if (!NT_SUCCESS(status)) return status;
            load->At += used;
            *id = event.Id;
            *received = event.Length;
            RtlCopyMemory(payload,event.Payload,min(event.Length,capacity));
            return 0;
        }
        load->Size = load->At = 0;
        if (KeQueryInterruptTime() >= load->ReplyDeadline) return STATUS_IO_TIMEOUT;
        // One read gives up before the chip may. Where a chip has two IN pipes, no
        // source says on which one its ROM answers: look at them in turn, and stay
        // with the one that has worked.
        status = AicUsbRead(load->Bus,load->Message,load->Buffer,sizeof(load->Buffer),&load->Size);
        if (!NT_SUCCESS(status)) {
            load->Size = 0;
            if (status != STATUS_IO_TIMEOUT) return status;
            if (load->Bus->MessageIn) load->Message = !load->Message;
        }
    }
}

static void LoadDelay(void *context, uint32_t milliseconds)
{
    LARGE_INTEGER time;
    UNREFERENCED_PARAMETER(context);
    time.QuadPart = -10000LL * milliseconds;
    KeDelayExecutionThread(KernelMode,FALSE,&time);
}

/* ---- Files --------------------------------------------------------------- */

PCSTR AicFirmwareBus(UCHAR bus)
{
    return bus == AIC_BUS_SDIO ? "sdio" : bus == AIC_BUS_PCIE ? "pcie" : "usb";
}

static BOOLEAN NotThere(NTSTATUS status)
{
    return status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_OBJECT_PATH_NOT_FOUND;
}

PCSTR AicFirmwareState(NTSTATUS status)
{
    if (NT_SUCCESS(status)) return "good";
    if (NotThere(status)) return "missing";
    if (status == STATUS_INVALID_IMAGE_FORMAT) return "wrong size";
    if (status == STATUS_INVALID_IMAGE_HASH) return "wrong contents";
    if (status == STATUS_SHARING_VIOLATION) return "in use";
    return "not readable";
}

static NTSTATUS OpenFolder(HANDLE parent, PCWSTR name, HANDLE *folder)
{
    OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING string;
    IO_STATUS_BLOCK io;
    RtlInitUnicodeString(&string,name);
    // \DriverData itself is a link of the system. Below it none is followed.
    InitializeObjectAttributes(&attributes,&string,
        OBJ_KERNEL_HANDLE|OBJ_CASE_INSENSITIVE|(parent ? OBJ_DONT_REPARSE : 0),parent,NULL);
    return ZwCreateFile(folder,FILE_LIST_DIRECTORY|FILE_TRAVERSE|SYNCHRONIZE,&attributes,&io,NULL,
        FILE_ATTRIBUTE_NORMAL,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,parent ? FILE_OPEN_IF : FILE_OPEN,
        FILE_DIRECTORY_FILE|FILE_SYNCHRONOUS_IO_NONALERT,NULL,0);
}

// AIC_FIRMWARE_FOLDER. Its place is documented for drivers and administrators
// alike (driver package isolation). What is created here inherits the access
// rights of \DriverData, where ordinary users have none.
static NTSTATUS OpenDropFolder(UCHAR bus, HANDLE *result)
{
    static const PCWSTR buses[] = { L"usb", L"sdio", L"pcie" }; // by aic_bus
    PCWSTR names[] = { L"\\DriverData", L"ClassFun", L"AIC8800", NULL };
    HANDLE folder = NULL;
    if (bus >= RTL_NUMBER_OF(buses)) return STATUS_NOT_SUPPORTED;
    names[RTL_NUMBER_OF(names) - 1] = buses[bus];
    for (ULONG i = 0; i < RTL_NUMBER_OF(names); i++) {
        HANDLE next = NULL;
        const NTSTATUS status = OpenFolder(folder,names[i],&next);
        if (folder) ZwClose(folder);
        if (!NT_SUCCESS(status)) return status;
        folder = next;
    }
    *result = folder;
    return STATUS_SUCCESS;
}

VOID AicFirmwareOpen(WDFDEVICE device, UCHAR bus, AIC_FIRMWARE_SET *set)
{
    // A directory that cannot be opened has no files; the other one may.
    if (!NT_SUCCESS(IoGetDriverDirectory(WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(device)),
            DriverDirectoryImage,0,&set->Directories[0]))) set->Directories[0] = NULL;
    set->Folder = OpenDropFolder(bus,&set->Directories[1]);
}

VOID AicFirmwareClose(AIC_FIRMWARE_SET *set)
{
    for (ULONG i = 0; i < set->Count; i++) ExFreePool(set->Files[i]);
    set->Count = 0;
    for (ULONG i = 0; i < RTL_NUMBER_OF(set->Directories); i++) {
        if (set->Directories[i]) ZwClose(set->Directories[i]);
        set->Directories[i] = NULL;
    }
}

static NTSTATUS ReadImage(HANDLE directory, const aic_firmware *spec, UCHAR **result, UCHAR *digest)
{
    OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING name;
    WCHAR wide[AIC_FIRMWARE_NAME_MAX];
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION info;
    HANDLE file = NULL;
    UCHAR *bytes = NULL;
    NTSTATUS status;
    ULONG i;
    for (i = 0; i < AIC_FIRMWARE_NAME_MAX - 1 && spec->name[i]; i++) wide[i] = (WCHAR)spec->name[i];
    wide[i] = 0;
    RtlInitUnicodeString(&name,wide);
    InitializeObjectAttributes(&attributes,&name,OBJ_KERNEL_HANDLE|OBJ_CASE_INSENSITIVE|OBJ_DONT_REPARSE,directory,NULL);
    // Everything is shared, so that a look at the file is no obstacle for whoever
    // replaces it. What counts is the hash of the bytes that were read.
    status = ZwCreateFile(&file,FILE_READ_DATA|FILE_READ_ATTRIBUTES|SYNCHRONIZE,&attributes,&io,NULL,
        FILE_ATTRIBUTE_NORMAL,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,FILE_OPEN,
        FILE_NON_DIRECTORY_FILE|FILE_SYNCHRONOUS_IO_NONALERT,NULL,0);
    if (!NT_SUCCESS(status)) return status;
    status = ZwQueryInformationFile(file,&io,&info,sizeof(info),FileStandardInformation);
    if (!NT_SUCCESS(status)) goto done;
    // Before the allocation, so that a wrong file cannot choose its size.
    if (info.EndOfFile.QuadPart != spec->size) { status = STATUS_INVALID_IMAGE_FORMAT; goto done; }
    bytes = ExAllocatePool2(POOL_FLAG_PAGED,spec->size,'fUiA');
    if (!bytes) { status = STATUS_INSUFFICIENT_RESOURCES; goto done; }
    status = ZwReadFile(file,NULL,NULL,NULL,&io,bytes,spec->size,NULL,NULL);
    if (!NT_SUCCESS(status)) goto done;
    if (io.Information != spec->size) { status = STATUS_END_OF_FILE; goto done; }
    status = BCryptHash(BCRYPT_SHA256_ALG_HANDLE,NULL,0,bytes,spec->size,digest,AIC_SHA256_SIZE);
    if (!NT_SUCCESS(status)) goto done;
    if (RtlCompareMemory(digest,spec->sha256,AIC_SHA256_SIZE) != AIC_SHA256_SIZE) {
        status = STATUS_INVALID_IMAGE_HASH;
        goto done;
    }
    *result = bytes;
    bytes = NULL;
done:
    if (bytes) ExFreePool(bytes);
    ZwClose(file);
    return status;
}

// From the first directory that has a good one. The status tells what is wrong
// with a file that is there, rather than that the other directory has none.
static NTSTATUS FindImage(const AIC_FIRMWARE_SET *set, const aic_firmware *spec, UCHAR **result, UCHAR *digest)
{
    NTSTATUS worst = NT_SUCCESS(set->Folder) ? STATUS_OBJECT_NAME_NOT_FOUND : set->Folder;
    for (ULONG i = 0; i < RTL_NUMBER_OF(set->Directories); i++) {
        NTSTATUS status;
        if (!set->Directories[i]) continue;
        status = ReadImage(set->Directories[i],spec,result,digest);
        if (NT_SUCCESS(status)) return status;
        if (!NotThere(status)) worst = status;
    }
    return worst;
}

int AicFirmwareImage(void *context, const aic_firmware *firmware, const uint8_t **bytes,
                     uint32_t *size, uint8_t sha256[AIC_SHA256_SIZE])
{
    AIC_FIRMWARE_SET *set = context;
    NTSTATUS status;
    if (set->Count >= AIC_LOAD_IMAGE_MAX) return STATUS_INSUFFICIENT_RESOURCES;
    status = FindImage(set,firmware,&set->Files[set->Count],sha256);
    if (!NT_SUCCESS(status)) {
        set->Refused = TRUE;
        return status;
    }
    *bytes = set->Files[set->Count++];
    *size = firmware->size;
    return 0;
}

BOOLEAN AicFirmwareCheck(WDFDEVICE device, AIC_FIRMWARE_LIST *list)
{
    AIC_FIRMWARE_SET set = {0};
    BOOLEAN complete = TRUE;
    AicFirmwareOpen(device,list->Bus,&set);
    for (ULONG i = 0; i < list->Count; i++) {
        const aic_firmware *file = list->Files[i].File;
        UCHAR digest[AIC_SHA256_SIZE], *bytes = NULL;
        NTSTATUS status;
        list->Files[i].Changed = FALSE;
        if (list->Files[i].Status == STATUS_SUCCESS) continue;
        status = FindImage(&set,file,&bytes,digest);
        if (bytes) ExFreePool(bytes);
        if (!NT_SUCCESS(status)) complete = FALSE;
        if (status == list->Files[i].Status) continue;
        list->Files[i].Status = status;
        list->Files[i].Changed = TRUE;
        DbgPrintEx(DPFLTR_IHVNETWORK_ID,NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
            "aic8800: firmware file %s%s\\%s: %s (%08lx)\n",AIC_FIRMWARE_FOLDER,AicFirmwareBus(list->Bus),file->name,
            AicFirmwareState(status),status);
    }
    AicFirmwareClose(&set);
    return complete;
}

VOID AicFirmwareList(WDFDEVICE device, const aic_loader *loader, AIC_FIRMWARE_LIST *list)
{
    RtlZeroMemory(list,sizeof(*list));
    list->Bus = loader->device->bus;
    for (ULONG i = 0; i < loader->file_count; i++) {
        const aic_firmware *file = aic_firmware_get(loader->files[i]);
        if (!file) continue;
        list->Files[list->Count].File = file;
        list->Files[list->Count++].Status = STATUS_PENDING; // so that each is reported
    }
    (VOID)AicFirmwareCheck(device,list);
}

/* ---- Loading ------------------------------------------------------------- */

static NTSTATUS LoadStatus(aic_load_status result, const aic_loader *loader)
{
    switch (result) {
    case AIC_LOAD_OK: return STATUS_SUCCESS;
    case AIC_LOAD_BUS: return NT_SUCCESS(loader->callback_status) ? STATUS_UNSUCCESSFUL : loader->callback_status;
    case AIC_LOAD_PROTOCOL: return STATUS_DEVICE_PROTOCOL_ERROR;
    case AIC_LOAD_ECHO:
    case AIC_LOAD_REFUSED: return STATUS_DEVICE_DATA_ERROR;
    case AIC_LOAD_FIRMWARE: return STATUS_INVALID_IMAGE_HASH;
    case AIC_LOAD_TIMEOUT: return STATUS_IO_TIMEOUT;
    default: return STATUS_NOT_SUPPORTED;
    }
}

static int LoadFile(void *context, const aic_firmware *firmware, const uint8_t **bytes,
                    uint32_t *size, uint8_t sha256[AIC_SHA256_SIZE])
{
    return AicFirmwareImage(&((USB_LOAD *)context)->Files,firmware,bytes,size,sha256);
}

// The value WakeOnLan of the device that gets the firmware: any but 0 also gives it the
// setting for wake-on-WLAN. Off without it. The Wi-Fi driver has a value of the same name.
static BOOLEAN WakeWanted(WDFDEVICE device)
{
    DECLARE_CONST_UNICODE_STRING(name,L"WakeOnLan");
    WDFKEY key;
    ULONG value = 0;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,WDF_NO_OBJECT_ATTRIBUTES,&key))) return FALSE;
    if (!NT_SUCCESS(WdfRegistryQueryULong(key,&name,&value))) value = 0;
    WdfRegistryClose(key);
    return value != 0;
}

NTSTATUS AicUsbLoad(WDFDEVICE device, AIC_USB *bus, const aic_device_id *id, aic_loader *loader, AIC_FIRMWARE_LIST *missing)
{
    static const aic_load_ops ops = { LoadSend, LoadReceive, LoadDelay, LoadFile };
    aic_load_status result;
    BOOLEAN refused;
    NTSTATUS status;
    USB_LOAD *load = ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*load),'pUiA');
    RtlZeroMemory(missing,sizeof(*missing));
    aic_load_init(loader,&ops,load,id);
    if (!load) return STATUS_INSUFFICIENT_RESOURCES;
    loader->wake = WakeWanted(device);
    load->Bus = bus;
    load->Message = TRUE;
    load->Deadline = KeQueryInterruptTime() + 1200000000ULL;
    AicFirmwareOpen(device,id->bus,&load->Files);
    result = aic_load(loader);
    status = LoadStatus(result,loader);
    DbgPrintEx(DPFLTR_IHVNETWORK_ID,result == AIC_LOAD_OK ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
        "aic8800: %04x:%04x identity %08x ROM %u: load %d status %08lx, last request %x address %08x, %u register mismatches\n",
        id->vendor,id->product,loader->identity,loader->sub_id,result,status,
        loader->last_request,loader->last_address,loader->register_mismatches);
    refused = load->Files.Refused;
    AicFirmwareClose(&load->Files);
    ExFreePool(load);
    loader->context = NULL;
    RtlZeroMemory(loader->images,sizeof(loader->images));
    // The files come before the first change that cannot be undone; the other
    // condition only guards that rule.
    if (refused && !loader->committed) AicFirmwareList(device,loader,missing);
    return status;
}

NTSTATUS AicUsbPrepareChip(WDFDEVICE device, AIC_USB *bus, AIC_USB_CHIP *chip)
{
    USB_DEVICE_DESCRIPTOR descriptor;
    aic_loader *loader;
    NTSTATUS status;
    RtlZeroMemory(chip,sizeof(*chip));
    WdfUsbTargetDeviceGetDeviceDescriptor(bus->Usb,&descriptor);
    chip->Id = aic_device_find(AIC_BUS_USB,descriptor.idVendor,descriptor.idProduct);
    if (!chip->Id || chip->Id->stage == AIC_STAGE_BOOT) return STATUS_NOT_SUPPORTED;
    // The boot driver has loaded these, and they need nothing else.
    if (chip->Id->stage == AIC_STAGE_RUNNING && chip->Id->chip != AIC_CHIP_8800) return STATUS_SUCCESS;
    loader = ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*loader),'lUiA');
    if (!loader) return STATUS_INSUFFICIENT_RESOURCES;
    status = AicUsbLoad(device,bus,chip->Id,loader,&chip->Missing);
    chip->Revision = loader->chip_id;
    chip->HVariant = loader->h_variant != 0;
    ExFreePool(loader);
    return status;
}

// Loading is off until the INF of a chip that was tried sets the value to 1.
NTSTATUS AicBootSelected(WDFDEVICE device, BOOLEAN *selected)
{
    DECLARE_CONST_UNICODE_STRING(name,L"UsbD80FirmwareProfile");
    WDFKEY key;
    ULONG value = 0;
    NTSTATUS status;
    *selected = FALSE;
    status = WdfDeviceOpenRegistryKey(device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,WDF_NO_OBJECT_ATTRIBUTES,&key);
    if (!NT_SUCCESS(status)) return status;
    status = WdfRegistryQueryULong(key,&name,&value);
    WdfRegistryClose(key);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND) return STATUS_SUCCESS;
    if (!NT_SUCCESS(status)) return status;
    if (value > 1) return STATUS_NOT_SUPPORTED;
    *selected = value == 1;
    return STATUS_SUCCESS;
}

// Load a chip whose boot ROM is on the bus; it returns under another product
// number.
NTSTATUS AicBootLoad(WDFDEVICE device, AIC_USB *bus, BOOLEAN *attempted, AIC_FIRMWARE_LIST *missing)
{
    WDF_USB_DEVICE_INFORMATION info;
    USB_DEVICE_DESCRIPTOR descriptor;
    const aic_device_id *id;
    aic_loader *loader;
    NTSTATUS status;
    RtlZeroMemory(missing,sizeof(*missing));
    WdfUsbTargetDeviceGetDeviceDescriptor(bus->Usb,&descriptor);
    id = aic_device_find(AIC_BUS_USB,descriptor.idVendor,descriptor.idProduct);
    if (!id || id->stage != AIC_STAGE_BOOT) return STATUS_NOT_SUPPORTED;
    // A full-speed link means bad wiring; the network would be useless on it.
    WDF_USB_DEVICE_INFORMATION_INIT(&info);
    status = WdfUsbTargetDeviceRetrieveInformation(bus->Usb,&info);
    if (!NT_SUCCESS(status)) return status;
    if (!(info.Traits & WDF_USB_DEVICE_TRAIT_AT_HIGH_SPEED) && descriptor.bcdUSB < 0x0300) return STATUS_NOT_SUPPORTED;
    loader = ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*loader),'lUiA');
    if (!loader) return STATUS_INSUFFICIENT_RESOURCES;
    status = AicUsbLoad(device,bus,id,loader,missing);
    // A half-loaded chip takes no second try before it is reset. After a
    // success, only its return under the other number proves the handoff.
    *attempted = loader->committed != 0;
    ExFreePool(loader);
    return status;
}
