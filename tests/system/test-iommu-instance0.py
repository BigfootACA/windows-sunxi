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
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "switch"
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    "-x", "c", "-", "-o", str(path)], input=code, text=True, check=True)
    subprocess.run([str(path)], check=True)
