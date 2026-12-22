// Linux v6.18 axp20x-regulator.c, axp20x.c, axp20x.h; BSP 65cfe558
// axp2101-regulator.c, axp2101.c and axp2101.h.
static const RAIL Axp313a[] = {
    {"dcdc1",0x10,1,0x13,127,106,13}, {"dcdc2",0x10,2,0x14,127,87,2},
    {"dcdc3",0x10,4,0x15,127,87,14}, {"aldo1",0x10,8,0x16,31,30,10},
    {"dldo1",0x10,16,0x17,31,30,10}, {"rtc-ldo",0,0,0,0,0,12}
};
static const RAIL Axp717[] = {
    {"dcdc1",0x80,1,0x83,127,87,2},
    {"dcdc2",0x80,2,0x84,127,106,13},
    {"dcdc3",0x80,4,0x85,127,102,14},
    {"dcdc4",0x80,8,0x86,127,27,1},
    {"aldo1",0x90,1,0x93,31,30,10},
    {"aldo2",0x90,2,0x94,31,30,10},
    {"aldo3",0x90,4,0x95,31,30,10},
    {"aldo4",0x90,8,0x96,31,30,10},
    {"bldo1",0x90,16,0x97,31,30,10},
    {"bldo2",0x90,32,0x98,31,30,10},
    {"bldo3",0x90,64,0x99,31,30,10},
    {"bldo4",0x90,128,0x9a,31,30,10},
    {"cldo1",0x91,1,0x9b,31,30,10},
    {"cldo2",0x91,2,0x9c,31,30,10},
    {"cldo3",0x91,4,0x9d,31,30,10},
    {"cldo4",0x91,8,0x9e,31,30,10},
    {"cpusldo",0x91,16,0x9f,31,18,15},
    {"boost",0x19,16,0x1e,0xf0,15,16}
};
static const RAIL Axp2202[] = {
    {"dcdc1",0x80,1,0x83,127,87,2},
    {"dcdc2",0x80,2,0x84,127,106,13},
    {"dcdc3",0x80,4,0x85,127,102,14},
    {"dcdc4",0x80,8,0x86,31,27,1},
    {"aldo1",0x90,1,0x93,31,30,10},
    {"aldo2",0x90,2,0x94,31,30,10},
    {"aldo3",0x90,4,0x95,31,30,10},
    {"aldo4",0x90,8,0x96,31,30,10},
    {"bldo1",0x90,16,0x97,31,30,10},
    {"bldo2",0x90,32,0x98,31,30,10},
    {"bldo3",0x90,64,0x99,31,30,10},
    {"bldo4",0x90,128,0x9a,31,30,10},
    {"cldo1",0x91,1,0x9b,31,30,10},
    {"cldo2",0x91,2,0x9c,31,30,10},
    {"cldo3",0x91,4,0x9d,31,30,10},
    {"cldo4",0x91,8,0x9e,31,30,10},
    {"cpusldo",0x91,16,0x9f,31,18,15},
    {"rtcldo",0,0,0,0,0,12}
};
static const CHIP Chip8191 = {Axp8191,RTL_NUMBER_OF(Axp8191),0x0e,0x41,0x49,0x20,0x40,FALSE,4};
static const CHIP Chip2202 = {Axp2202,RTL_NUMBER_OF(Axp2202),3,0x41,0x49,2,1,FALSE,5};
static const CHIP Chip717 = {Axp717,RTL_NUMBER_OF(Axp717),0xff,0x41,0x49,2,1,FALSE,5};
static const CHIP Chip313a = {Axp313a,RTL_NUMBER_OF(Axp313a),0xff,0x20,0x21,64,128,FALSE,1};
static const CHIP Chip323 = {Axp313a,RTL_NUMBER_OF(Axp313a),0xff,0x20,0x21,64,128,TRUE,1};
static const SUNXI_VARIANT Variants[] = {
    {"x-powers,axp8191",&Chip8191}, {"x-powers,axp2202",&Chip2202},
    {"x-powers,axp717",&Chip717}, {"x-powers,axp313a",&Chip313a}, {"x-powers,axp323",&Chip323}
};
#include "models.inc"
