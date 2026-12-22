#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -f "$tmp/model.c" "$tmp/run"; rmdir "$tmp"' EXIT
cat > "$tmp/model.c" <<'C'
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>
typedef const char *PCSTR;
typedef void VOID;
typedef uint32_t ULONG;
typedef int NTSTATUS,BOOLEAN;
typedef uint8_t UCHAR;
typedef void *PVOID,*WDFDEVICE;
#define TRUE 1
#define FALSE 0
#define NT_SUCCESS(s) ((s)>=0)
#define MAXULONG UINT32_MAX
#define RTL_NUMBER_OF(a) (sizeof(a)/sizeof((a)[0]))
enum {STATUS_SUCCESS=0,STATUS_DEVICE_NOT_READY=-1,STATUS_INVALID_PARAMETER=-2,STATUS_ACCESS_DENIED=-3,
STATUS_DEVICE_HARDWARE_ERROR=-4,STATUS_DEVICE_DATA_ERROR=-5,STATUS_NOT_SUPPORTED=-6,STATUS_DEVICE_BUSY=-7};
C
sed -n '/^typedef struct { PCSTR Node;/,/^typedef struct {PCSTR Name/p' driver.c >> "$tmp/model.c"
cat >> "$tmp/model.c" <<'C'
typedef struct { const CHIP *Chip;BOARD_RAIL Rails[40];BOOLEAN Online,SlaveDcdc2;
struct {uint64_t Token;ULONG Rail,Rights,Uv;BOOLEAN On;} Claims[64];
BOOLEAN EnabledHere[40],LegacyHold[40]; } PMIC;
#define PmicContext(c) ((PMIC *)(c))
static UCHAR regs[256];static unsigned writes,fail;
static NTSTATUS ReadReg(PMIC*p,UCHAR a,UCHAR*v){(void)p;*v=regs[a];return 0;}
static NTSTATUS WriteReg(PMIC*p,UCHAR a,UCHAR v){(void)p;regs[a]=v;return ++writes==fail?-1:0;}
C
sed -n '1,/^#include "variants.inc"/{ /^#include/!p; }; /^static ULONG Decode/,/^static NTSTATUS ParseRails/{ /^static NTSTATUS ParseRails/!p; }; /^typedef enum { EnableRail/,/^#include "leases.inc"/{ /^#include/!p; }' regulator.inc >> "$tmp/model.c"
sed -n '/^static BOOLEAN Depends/,/^static NTSTATUS RailOperation/{ /^static NTSTATUS RailOperation/!p; }; /^static NTSTATUS Enabled/,/^static NTSTATUS Info/{ /^static NTSTATUS Info/!p; }; /^static NTSTATUS VoteLocked/,/^static NTSTATUS Vote(/{ /^static NTSTATUS Vote(/!p; }' leases.inc >> "$tmp/model.c"
cat >> "$tmp/model.c" <<'C'
int main(void){
    CHIP chip={.Table=Axp8191,.Count=40};PMIC p={.Chip=&chip,.Online=1};
    p.Rails[24]=(BOARD_RAIL){.Name="io",.Supply="",.Minimum=500000,.Maximum=3400000};
    p.Rails[37]=(BOARD_RAIL){.Name="switch",.Supply="unknown"};
    ResolveParents(&p);assert(p.Rails[24].GraphKnown&&!p.Rails[37].GraphKnown);
    p.Rails[24].Supply="switch";p.Rails[37].Supply="io";ResolveParents(&p);
    p.Rails[24].Supply="";ResolveParents(&p);
    p.Claims[0].Rights=7;p.Claims[0].Rail=24;p.Claims[1]=p.Claims[0];
    regs[0x33]=0xa0;regs[0x21]=0x10;
    fail=1;assert(VoteLocked(&p,0,TRUE,1800000)<0&&regs[0x33]==0xa0&&!p.Claims[0].On);
    fail=0;assert(!VoteLocked(&p,0,TRUE,1800000)&&regs[0x33]==0xad&&regs[0x21]==0x90);
    assert(VoteLocked(&p,1,TRUE,1900000)==STATUS_DEVICE_BUSY);
    assert(!VoteLocked(&p,1,TRUE,1800000));
    assert(!VoteLocked(&p,0,FALSE,0)&&regs[0x21]==0x90);
    assert(!VoteLocked(&p,1,FALSE,0)&&regs[0x21]==0x10);
    p.Rails[24].Protected=1;assert(!VoteLocked(&p,0,TRUE,0)&&!VoteLocked(&p,0,FALSE,0)&&regs[0x21]==0x90);
    ULONG uv=0;p.Rails[37].Name="switch";assert(RailLocked(&p,37,GetUv,&uv)==STATUS_NOT_SUPPORTED);
    p.Rails[24].Minimum=MAXULONG;uv=1700000;assert(RailLocked(&p,24,SetUv,&uv)==STATUS_INVALID_PARAMETER);
}
C
cc -std=c11 -Wall -Wextra -Werror "$tmp/model.c" -o "$tmp/run"
"$tmp/run"
echo 'AXP8191 simulated SPB rail checks passed'
