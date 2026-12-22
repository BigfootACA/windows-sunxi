#include <ntstrsafe.h>
// Device Manager name from the INF's model list (HKR\Models, sunxi_axp_pmic.inf
// PmicModelReg). Value names are "<compatible>#<chip id, 2 hex digits>" for
// chips with an ID register and "<compatible>" otherwise; the exact id entry
// wins, the plain compatible entry is the fallback. No entry keeps the INF
// device description. Nothing here names a model.
static VOID PmicSetModel(WDFDEVICE device, PCSTR compatible, BOOLEAN hasId, UCHAR id)
{
    DECLARE_UNICODE_STRING_SIZE(name, 80);
    DECLARE_CONST_UNICODE_STRING(models, L"Models");
    WCHAR model[128];
    UNICODE_STRING value = {0, sizeof(model) - sizeof(WCHAR), model};
    WDFKEY hw = NULL, key = NULL;
    NTSTATUS status = WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
        WDF_NO_OBJECT_ATTRIBUTES, &hw);
    if (NT_SUCCESS(status))
        status = WdfRegistryOpenKey(hw, &models, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    for (int pass = hasId ? 0 : 1; NT_SUCCESS(status) && pass < 2; pass++) {
        status = pass == 0 ? RtlUnicodeStringPrintf(&name, L"%S#%02x", compatible, id)
                           : RtlUnicodeStringPrintf(&name, L"%S", compatible);
        if (!NT_SUCCESS(status)) break;
        value.Length = 0;
        status = WdfRegistryQueryUnicodeString(key, &name, NULL, &value);
        if (NT_SUCCESS(status) && value.Length) break;
        status = pass == 0 ? STATUS_SUCCESS : STATUS_NOT_FOUND;
    }
    if (NT_SUCCESS(status)) {
        model[value.Length / sizeof(WCHAR)] = 0;
        status = IoSetDevicePropertyData(WdfDeviceWdmGetPhysicalDevice(device),
            &DEVPKEY_Device_FriendlyName, LOCALE_NEUTRAL, PLUGPLAY_PROPERTY_PERSISTENT,
            DEVPROP_TYPE_STRING, value.Length + sizeof(WCHAR), model);
    }
    KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "sunxi_axp_pmic: model %s id %02x -> %wZ %08lx\n",
        compatible, id, NT_SUCCESS(status) ? &value : &name, (ULONG)status));
    if (key) WdfRegistryClose(key);
    if (hw) WdfRegistryClose(hw);
}
