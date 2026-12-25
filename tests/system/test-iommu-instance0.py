#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the actual instance-0 driver switch routines with failed MMIO writes."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[2] / "drivers/sunxi_iommu/driver.c").read_text()


def section(a, b):
    start = source.index(a)
    return source[start:source.index(b, start)]


header = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t ULONG;
typedef int BOOLEAN, NTSTATUS;
typedef void VOID;
#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_CONFIGURATION_ERROR (-1)
#define STATUS_DEVICE_HARDWARE_ERROR (-2)
#define SUNXI_IOMMU_MASTER_USB 0
#define SUNXI_IOMMU_MASTER_CSI 1
#define SUNXI_IOMMU_MASTER_ISP 2
#define SUNXI_IOMMU_MASTER_VE_ENC 3
typedef struct {
    uint64_t L1Pa;
    BOOLEAN Enabled0;
    ULONG TranslatedMasters;
    ULONG Inst0BypassFound;
} IOMMU_DEVICE;
"""
mmio = r"""
static ULONG reg[0x1000/4], dropped, writes, allow, drop_value;
static void check(ULONG inst, ULONG off) {
    assert(!inst && off < sizeof(reg) && off%4 == 0);
    if (off >= 0x400) assert(allow & (1u << ((off-0x400)/0x200)));
}
static ULONG Rd(IOMMU_DEVICE *d, ULONG inst, ULONG off) {
    (void)d;
    check(inst,off);
    return reg[off/4];
}
static void Wr(IOMMU_DEVICE *d, ULONG inst, ULONG off, ULONG v) {
    check(inst,off);
    ++writes;
    if (off == dropped && v == drop_value) return;
    if (off == R_ENABLE && v) {
        assert(reg[MIC(0,MIC_BYP)/4] == 1);
        assert(reg[R_TTB/4] == d->L1Pa >> 14);
    }
    reg[off/4]=v;
}
static void FlushInstanceLocked(IOMMU_DEVICE *d, ULONG inst) {
    assert(!inst && !d->Enabled0);
}
static void reset(IOMMU_DEVICE *d) {
    memset(reg,0,sizeof(reg));
    *d = (IOMMU_DEVICE){.L1Pa = 0x100004000ull, .TranslatedMasters = 1u<<6};
    writes=0;
    dropped=UINT32_MAX;
    drop_value=1;
    allow=1u|8u;
    reg[MIC(3,MIC_BYP)/4]=1;
}
"""
tests = r"""
int main(void) {
    IOMMU_DEVICE d;
    reset(&d);
    assert(!Instance0SwitchLocked(&d,3,FALSE) && !writes);
    reg[R_ENABLE/4]=1;
    assert(Instance0SwitchLocked(&d,3,TRUE) && !writes);
    reset(&d);
    dropped=MIC(0,MIC_BYP);
    assert(Instance0SwitchLocked(&d,3,TRUE) && !d.Enabled0 && !reg[R_TTB/4]);
    reset(&d);
    dropped=R_TTB; drop_value=d.L1Pa>>14;
    assert(Instance0SwitchLocked(&d,3,TRUE) && !d.Enabled0 && !reg[R_ENABLE/4]);
    reset(&d);
    dropped=R_ENABLE;
    assert(Instance0SwitchLocked(&d,3,TRUE) && !d.Enabled0 && !reg[R_INT_ENABLE/4]);
    reset(&d);
    dropped=MIC(3,MIC_BYP);drop_value=0;
    assert(Instance0SwitchLocked(&d,3,TRUE) && !d.Enabled0 && d.TranslatedMasters==64);
    reset(&d);
    assert(!Instance0SwitchLocked(&d,3,TRUE) && d.Enabled0 && d.TranslatedMasters==72);
    unsigned before=writes;
    assert(!Instance0SwitchLocked(&d,3,TRUE) && writes==before);
    allow=1u|2u;
    reg[MIC(1,MIC_BYP)/4]=1;
    dropped=MIC(1,MIC_BYP);drop_value=0;
    assert(Instance0SwitchLocked(&d,1,TRUE) && d.Enabled0 && d.TranslatedMasters==72);
    dropped=UINT32_MAX;
    assert(!Instance0SwitchLocked(&d,1,TRUE) && d.TranslatedMasters==74);
    allow=1u|8u;
    dropped=MIC(3,MIC_BYP);drop_value=1;
    assert(Instance0SwitchLocked(&d,3,FALSE) && d.Enabled0 && d.TranslatedMasters==74);
    dropped=UINT32_MAX;
    assert(!Instance0SwitchLocked(&d,3,FALSE) && d.Enabled0 && d.TranslatedMasters==66);
    allow=1u|2u;
    dropped=R_ENABLE;drop_value=0;
    assert(Instance0SwitchLocked(&d,1,FALSE) && d.Enabled0 && d.TranslatedMasters==66);
    dropped=UINT32_MAX;
    assert(!Instance0SwitchLocked(&d,1,FALSE) && !d.Enabled0 && d.TranslatedMasters==64);
    reset(&d);
    assert(!Instance0SwitchLocked(&d,3,TRUE));
    dropped=MIC(3,MIC_BYP);drop_value=1;
    assert(!Instance0SwitchLocked(&d,3,FALSE) && !d.Enabled0 && d.TranslatedMasters==64);
    puts("PASS: USB bypass, TTB, enable, port readback, shared owners, last release, retry");
}
"""
code = (header + section("#define IOMMU_INSTANCE0_MASTERS", "#define PD_SHIFT")
        + mmio + section("static BOOLEAN Instance0UpLocked", "/* Passive. CSI / ISP") + tests)

# Registry policy: Parameters\Enable / EnableOnce and Parameters\Instance0 / Instance0Once.
policy = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t ULONG;
typedef int BOOLEAN, NTSTATUS, WDFKEY;
#define VOID void
#define TRUE 1
#define FALSE 0
#define KEY_READ 1
#define KEY_WRITE 2
#define WDF_NO_OBJECT_ATTRIBUTES 0
#define NT_SUCCESS(s) ((s) >= 0)
#define SUNXI_IOMMU_MASTER_CSI 1
#define SUNXI_IOMMU_MASTER_ISP 2
#define SUNXI_IOMMU_MASTER_VE_ENC 3
#define DECLARE_CONST_UNICODE_STRING(n, s) const char *n = (const char *)(s)
enum { MISSING, DWORD, STRING };
static struct { const char *name; int type; ULONG value; } val[4] = {
    {"Enable"}, {"EnableOnce"}, {"Instance0"}, {"Instance0Once"}};
static int open_status, flushes;
static int WdfGetDriver(void) { return 0; }
static int WdfDriverOpenParametersRegistryKey(int d, int a, int o, WDFKEY *k) {
    (void)d; (void)a; (void)o; *k = 1; return open_status;
}
static int find(const char *const *n) {
    for (int i = 0; i < 4; ++i) if (!strcmp(*n, val[i].name)) return i;
    assert(0); return -1;
}
static NTSTATUS WdfRegistryQueryULong(WDFKEY k, const char *const *n, ULONG *v) {
    int i = find(n); assert(k);
    if (val[i].type != DWORD) return val[i].type == STRING ? -1 : -2;
    *v = val[i].value; return 0;
}
static NTSTATUS WdfRegistryAssignULong(WDFKEY k, const char *const *n, ULONG v) {
    (void)k; val[find(n)].value = v; return 0;
}
static int WdfRegistryWdmGetHandle(WDFKEY k) { return k; }
static NTSTATUS ZwFlushKey(int h) { (void)h; ++flushes; return 0; }
static void WdfRegistryClose(WDFKEY k) { assert(k); }
static void set(int i, int type, ULONG v) { val[i].type = type; val[i].value = v; }
"""
policy_tests = r"""
int main(void) {
    assert(IommuMayEnable());                   /* nothing set */
    set(0, STRING, 0); assert(IommuMayEnable());  /* an empty string from an offline installer */
    set(0, DWORD, 1);  assert(IommuMayEnable());
    set(1, DWORD, 1);  assert(IommuMayEnable() && val[1].value == 1);  /* not used up while on */
    set(0, DWORD, 0); set(1, MISSING, 0); assert(!IommuMayEnable());
    open_status = -1; assert(!IommuMayEnable()); open_status = 0;
    assert(Instance0OptIn() == IOMMU_INST0_DEFAULT);
    assert(IOMMU_INST0_DEFAULT_MASTERS == ((1u << 1) | (1u << 2) | (1u << 3)));     /* camera, ISP, encoder */
    set(2, DWORD, 0); assert(Instance0OptIn() == IOMMU_INST0_REFUSED);
    set(2, DWORD, 1); assert(Instance0OptIn() == IOMMU_INST0_ALLOWED);
    set(2, MISSING, 0); set(3, DWORD, 1);
    assert(Instance0OptIn() == IOMMU_INST0_ALLOWED && val[3].value == 0 && flushes == 1);
    assert(Instance0OptIn() == IOMMU_INST0_DEFAULT);
    set(1, DWORD, 1);                           /* Enable is 0: one boot, and later starts of it */
    assert(IommuMayEnable() && val[1].value == 0 && IommuMayEnable());
    puts("PASS: enable policy, default instance-0 masters, one-boot switches");
}
"""


def plain(text):    # wide literals and NULL keys do not exist here
    return text.replace('L"', '"').replace("WDFKEY key = NULL;", "WDFKEY key = 0;")


policy_code = (policy + section("#define IOMMU_INSTANCE0_MASTERS", "#define IOMMU_INSTANCE_BYTES")
               + plain(section("static ULONG Instance0OptIn", "/*\n * Register lock held; the requesting"))
               + plain(section("static BOOLEAN IommuMayEnable", "static EVT_WDF_DEVICE_PREPARE_HARDWARE"))
               + policy_tests)
with tempfile.TemporaryDirectory() as tmp:
    for name, text in (("switch", code), ("policy", policy_code)):
        path = Path(tmp) / name
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                        "-fsanitize=undefined", "-x", "c", "-", "-o", str(path)], input=text, text=True, check=True)
        subprocess.run([str(path)], check=True)
