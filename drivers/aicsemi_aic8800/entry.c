/* SPDX-License-Identifier: GPL-2.0-or-later */
// Driver entry of both services, see entry.h. The device decides which half gets
// it, not the name of the service.
#include "entry.h"
#include "chip/aic_chip.h"

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD EntryAdd;
EVT_WDF_DRIVER_UNLOAD EntryUnload;

// Only WiFiCx devices may be set up by the Wi-Fi half: NetAdapterCx would make a
// network device out of a boot ROM.
NTSTATUS EntryAdd(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    WDFMEMORY memory;
    size_t bytes = 0;
    const aic_device_id *id;
    const WCHAR *ids;
    NTSTATUS status = WdfFdoInitAllocAndQueryProperty(init,DevicePropertyHardwareID,PagedPool,
        WDF_NO_OBJECT_ATTRIBUTES,&memory);
    if (!NT_SUCCESS(status)) return status;
    ids = WdfMemoryGetBuffer(memory,&bytes);
    id = aic_device_from_ids((const uint16_t *)ids,bytes / sizeof(WCHAR));
    WdfObjectDelete(memory);
    return id && id->stage == AIC_STAGE_BOOT ? BootAdd(driver,init) : AicWifiAdd(driver,init);
}
VOID EntryUnload(WDFDRIVER driver)
{
    UNREFERENCED_PARAMETER(driver);
    AicWifiEvents(FALSE);
    BootEvents(FALSE);
}
NTSTATUS DriverEntry(PDRIVER_OBJECT object,PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;
    BootEvents(TRUE);
    AicWifiEvents(TRUE);
    WDF_DRIVER_CONFIG_INIT(&config,EntryAdd);
    config.EvtDriverUnload = EntryUnload;
    status = WdfDriverCreate(object,path,WDF_NO_OBJECT_ATTRIBUTES,&config,WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        AicWifiEvents(FALSE);
        BootEvents(FALSE);
    }
    return status;
}
