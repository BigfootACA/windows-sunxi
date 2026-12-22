// AXP8191 descriptors from axp2101-regulator.c in radxa/allwinner-bsp 65cfe558.
static const RAIL Axp8191[] = {
    {"dcdc1",0x10,1,0x12,31,28,1},
    {"dcdc2",0x10,2,0x13,127,87,2},
    {"dcdc3",0x10,4,0x14,127,87,3},
    {"dcdc4",0x10,8,0x15,127,87,4},
    {"dcdc5",0x10,16,0x16,127,87,5},
    {"dcdc6",0x10,32,0x17,127,112,6},
    {"dcdc7",0x10,64,0x18,127,87,7},
    {"dcdc8",0x10,128,0x19,127,104,8},
    {"dcdc9",0x11,1,0x1a,127,103,9},
    {"aldo1",0x20,1,0x24,31,29,10},
    {"aldo2",0x20,2,0x25,31,29,10},
    {"aldo3",0x20,4,0x26,31,29,10},
    {"aldo4",0x20,8,0x27,31,29,10},
    {"aldo5",0x20,16,0x28,31,29,10},
    {"aldo6",0x20,32,0x29,31,29,10},
    {"bldo1",0x20,64,0x2a,31,29,10},
    {"bldo2",0x20,128,0x2b,31,29,10},
    {"bldo3",0x21,1,0x2c,31,29,10},
    {"bldo4",0x21,2,0x2d,31,29,10},
    {"bldo5",0x21,4,0x2e,31,29,10},
    {"cldo1",0x21,8,0x2f,31,29,10},
    {"cldo2",0x21,16,0x30,31,29,10},
    {"cldo3",0x21,32,0x31,31,29,10},
    {"cldo4",0x21,64,0x32,31,29,10},
    {"cldo5",0x21,128,0x33,31,29,10},
    {"dldo1",0x22,1,0x34,31,29,10},
    {"dldo2",0x22,2,0x35,31,29,10},
    {"dldo3",0x22,4,0x36,31,29,10},
    {"dldo4",0x22,8,0x37,31,29,10},
    {"dldo5",0x22,16,0x38,31,29,10},
    {"dldo6",0x22,32,0x39,31,29,10},
    {"eldo1",0x22,64,0x3a,63,40,11},
    {"eldo2",0x22,128,0x3b,63,40,11},
    {"eldo3",0x23,1,0x3c,63,40,11},
    {"eldo4",0x23,2,0x3d,63,40,11},
    {"eldo5",0x23,4,0x3e,63,40,11},
    {"eldo6",0x23,8,0x3f,63,40,11},
    {"dc1sw1",0x11,8,0,0,0,0},
    {"dc1sw2",0x11,16,0,0,0,0},
    {"rtcldo",0,0,0,0,0,12}
};
#include "variants.inc"

static ULONG Decode(const RAIL *r, UCHAR n)
{
    if (n > r->Last) return 0;
    switch (r->Curve) {
    case 0: return 0;
    case 1: return 1000000u + 100000u * n;
    case 10: return 500000u + 100000u * n;
    case 11: return 500000u + 25000u * n;
    case 12: return 1800000u;
    case 13: if (n >= 88) return 1600000u + (n - 88u) * 100000u; break;
    case 14: if (n >= 71) return 1220000u + (n - 71u) * 20000u; break;
    case 15: return 500000u + 50000u * n;
    case 16: return 4550000u + 64000u * n;
    default:
        if (n <= 0x46) return 500000u + 10000u * n;
        if (n <= 0x57) return 1220000u + 20000u * (n - 0x47);
        if (r->Curve != 6) return 1900000u + 100000u * (n - 0x58);
        if (n <= 0x67) return 1800000u + 20000u * (n - 0x58);
        return 2440000u + 40000u * (n - 0x68);
    }
    return n <= 70 ? 500000u + 10000u * n : 1220000u + (n - 71u) * 20000u;
}

static VOID ResolveParents(PMIC *p)
{
    for (ULONG i=0;i<p->Chip->Count;i++) {
        BOARD_RAIL *b=&p->Rails[i];
        b->Parent=MAXULONG;
        if (!b->Name || !b->Supply || !*b->Supply) continue;
        for (ULONG k=0;k<p->Chip->Count;k++)
            if (p->Rails[k].Name && !strcmp(p->Rails[k].Name,b->Supply)) { b->Parent=k; break; }
    }
    for (ULONG i=0;i<p->Chip->Count;i++) {
        ULONG k=i;
        for (ULONG n=0;n<p->Chip->Count;n++) {
            BOARD_RAIL *b=&p->Rails[k];
            if (!b->Name) break;
            if (b->Parent==MAXULONG) {
                p->Rails[i].GraphKnown=b->Supply && !*b->Supply && strncmp(p->Chip->Table[k].Node,"dc1sw",5)!=0;
                break;
            }
            k=b->Parent;
        }
    }
}

static NTSTATUS ParseRails(PMIC *p)
{
    static const PCSTR keys[] = { "sunxi,regulator-nodes", "sunxi,regulator-names",
        "sunxi,regulator-min-microvolt", "sunxi,regulator-max-microvolt",
        "sunxi,regulator-always-on", "sunxi,regulator-boot-on", "sunxi,regulator-supplies" };
    SUNXI_ARG lists[RTL_NUMBER_OF(keys)], field[RTL_NUMBER_OF(keys)];
    ULONG i, j, k;
    NTSTATUS s;
    RtlZeroMemory(p->Rails, sizeof(p->Rails));
    for (j = 0; j < RTL_NUMBER_OF(keys); j++) {
        s = SunxiProperty(p->Dsd, keys[j], &lists[j]);
        if (!NT_SUCCESS(s)) return s;
    }
    for (i = 0; ; i++) {
        PCSTR node, name, supply;
        ULONGLONG values[4];
        ULONG ended = 0;
        for (j = 0; j < RTL_NUMBER_OF(keys); j++) {
            s = SunxiElement(lists[j], i, &field[j]);
            if (s == STATUS_NO_MORE_ENTRIES) ended++;
            else if (!NT_SUCCESS(s)) return STATUS_ACPI_INVALID_DATA;
        }
        if (ended == RTL_NUMBER_OF(keys)) { ResolveParents(p); return STATUS_SUCCESS; }
        if (ended || i >= p->Chip->Count ||
            !NT_SUCCESS(SunxiString(field[0], &node)) || !*node ||
            !NT_SUCCESS(SunxiString(field[1], &name)) || !*name ||
            !NT_SUCCESS(SunxiString(field[6], &supply))) return STATUS_ACPI_INVALID_DATA;
        for (j = 0; j < 4; j++)
            if (!NT_SUCCESS(SunxiInteger(field[j + 2], &values[j])) || values[j] > MAXULONG)
                return STATUS_ACPI_INVALID_DATA;
        if (values[2] > 1 || values[3] > 1 ||
            (values[0] != MAXULONG && values[1] != MAXULONG && values[0] > values[1]))
            return STATUS_ACPI_INVALID_DATA;
        for (k = 0; k < p->Chip->Count; k++)
            if (p->Rails[k].Name && strcmp(p->Rails[k].Name, name) == 0) return STATUS_ACPI_INVALID_DATA;
        for (k = 0; k < p->Chip->Count; k++)
            if (strcmp(p->Chip->Table[k].Node, node) == 0) break;
        if (k == p->Chip->Count || p->Rails[k].Name) return STATUS_ACPI_INVALID_DATA;
        p->Rails[k].Name = name;
        p->Rails[k].Supply = supply;
        p->Rails[k].Minimum = (ULONG)values[0];
        p->Rails[k].Maximum = (ULONG)values[1];
        p->Rails[k].Protected = (BOOLEAN)(values[2] || values[3]);
    }
}

static NTSTATUS GetRail(PVOID context, PCSTR name, ULONG *rail)
{
    PMIC *p = PmicContext((WDFDEVICE)context);
    ULONG k;
    NTSTATUS s = STATUS_DEVICE_NOT_READY;
    if (!name || !rail) return STATUS_INVALID_PARAMETER;
    WdfWaitLockAcquire(p->Lock, NULL);
    if (p->Online) {
        s = STATUS_NOT_FOUND;
        for (k = 0; k < p->Chip->Count; k++)
            if (p->Rails[k].Name && !strcmp(p->Rails[k].Name, name)) {
                *rail = k;
                s = STATUS_SUCCESS;
                break;
            }
    }
    WdfWaitLockRelease(p->Lock);
    return s;
}

typedef enum { EnableRail, DisableRail, SetUv, GetUv } OP;
static NTSTATUS RailLocked(PVOID context, ULONG k, OP op, ULONG *uv)
{
    PMIC *p = PmicContext((WDFDEVICE)context);
    const RAIL *r;
    BOARD_RAIL *b;
    NTSTATUS s = STATUS_DEVICE_NOT_READY;
    UCHAR address, mask, bits = 0, old, n;
    if (!uv) return STATUS_INVALID_PARAMETER;
    if (!p->Online) goto done;
    if (k >= p->Chip->Count) { s = STATUS_INVALID_PARAMETER; goto done; }
    r = &p->Chip->Table[k];
    b = &p->Rails[k];
    if (!p->Online || !b->Name || (p->SlaveDcdc2 && k == 1)) goto done;
    if (b->Faulted && op != GetUv) { s = STATUS_DEVICE_HARDWARE_ERROR; goto done; }
    if (op == DisableRail && b->Protected) { s = STATUS_ACCESS_DENIED; goto done; }
    if (op == SetUv && (b->Minimum == MAXULONG || b->Maximum == MAXULONG ||
                        *uv < b->Minimum || *uv > b->Maximum)) { s = STATUS_INVALID_PARAMETER; goto done; }
    if (op == GetUv && r->Curve == 12) { *uv = Decode(r,0); s = STATUS_SUCCESS; goto done; }
    if (op == EnableRail || op == DisableRail) {
        address = r->EnableReg;
        mask = r->EnableMask;
        if (op == EnableRail) bits = mask;
    } else {
        address = r->VoltageReg;
        mask = r->Mask;
        if (op == SetUv) {
            for (n = 0; n <= r->Last; n++) if (Decode(r,n) == *uv) break;
            if (n > r->Last) { s = STATUS_INVALID_PARAMETER; goto done; }
            bits = r->Curve == 16 ? (UCHAR)(n << 4) : n;
        }
    }
    if (!mask) { s = STATUS_NOT_SUPPORTED; goto done; }
    s = ReadReg(p, address, &old);
    if (!NT_SUCCESS(s)) goto done;
    if (op == GetUv) {
        *uv = Decode(r, r->Curve == 16 ? (old >> 4) : (old & mask));
        if (!*uv) s = STATUS_DEVICE_DATA_ERROR;
    } else if ((old & mask) != bits) {
        UCHAR observed;
        s = WriteReg(p,address,(UCHAR)((old & ~mask)|bits));
        NTSTATUS readStatus = ReadReg(p,address,&observed);
        if (!NT_SUCCESS(s) || !NT_SUCCESS(readStatus) || (observed & mask)!=bits) {
            if (NT_SUCCESS(s)) s=NT_SUCCESS(readStatus)?STATUS_DEVICE_DATA_ERROR:readStatus;
            if (!NT_SUCCESS(readStatus)) readStatus=ReadReg(p,address,&observed);
            if (!NT_SUCCESS(readStatus) || ((observed & mask)!=(old & mask) &&
                (!NT_SUCCESS(WriteReg(p,address,(UCHAR)((observed & ~mask)|(old & mask)))) ||
                 !NT_SUCCESS(ReadReg(p,address,&observed)) || (observed & mask)!=(old & mask)))) {
                b->Faulted=TRUE; s=STATUS_DEVICE_HARDWARE_ERROR;
            }
        }
    }
done:
    return s;
}
#include "leases.inc"
static NTSTATUS Enable(PVOID c, ULONG k) { ULONG value = 0; return RailOperation(c,k,EnableRail,&value); }
static NTSTATUS Disable(PVOID c, ULONG k) { ULONG value = 0; return RailOperation(c,k,DisableRail,&value); }
static NTSTATUS SetVoltage(PVOID c, ULONG k, ULONG uv) { return RailOperation(c,k,SetUv,&uv); }
static NTSTATUS GetVoltage(PVOID c, ULONG k, ULONG *uv) { return RailOperation(c,k,GetUv,uv); }
static VOID Ref(PVOID c) { WdfObjectReference((WDFDEVICE)c); }
static VOID Deref(PVOID c) { WdfObjectDereference((WDFDEVICE)c); }
static NTSTATUS RegisterRegulators(WDFDEVICE device)
{
    WDF_QUERY_INTERFACE_CONFIG config;
    SUNXI_REGULATOR_INTERFACE iface = {0};
    iface.Header.Size = sizeof(iface);
    iface.Header.Version = 1;
    iface.Header.Context = device;
    iface.Header.InterfaceReference = Ref;
    iface.Header.InterfaceDereference = Deref;
    iface.Get = GetRail;
    iface.Enable = Enable;
    iface.Disable = Disable;
    iface.SetVoltage = SetVoltage;
    iface.GetVoltage = GetVoltage;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&config, &iface.Header, &GUID_SUNXI_REGULATOR_INTERFACE, NULL);
    NTSTATUS s=WdfDeviceAddQueryInterface(device,&config);
    if (!NT_SUCCESS(s)) return s;
    SUNXI_REGULATOR_INTERFACE_V2 v2={{sizeof(v2),2,device,Ref,Deref},Claim,Info,Vote,ReleaseClaim};
    WDF_QUERY_INTERFACE_CONFIG_INIT(&config,&v2.Header,&GUID_SUNXI_REGULATOR_INTERFACE_V2,NULL);
    return WdfDeviceAddQueryInterface(device,&config);
}
