/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the VC-1 register layer (ve_hw_vc1.c) against a model of the
 * register file: offsets and fields as written out in
 * out/ref/ve-notes/vc1-a733-programming.md (literal constants here, not the
 * ve_hw.h names), the checks driven to every refusal.
 *
 *   cc -std=c11 -Wall -Wextra -Werror ve_hw_vc1.c test_ve_hw_vc1.c -o t && ./t
 */
#include <stdio.h>
#include <string.h>
#include "ve_hw.h"

typedef struct {
    uint32_t regs[0x400];
    uint32_t cmds[8];           /* V+28 commands in order */
    unsigned cmdCount;
    unsigned busyReads;         /* V+2C reads that report the bit reader busy */
    uint32_t vbvAtInit;         /* V+30 when the VLD was initialised */
    uint32_t statusClears;
} MOCK;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK *m = ctx;
    if (off == 0x32Cu && m->busyReads) {
        m->busyReads--;
        return m->regs[off / 4u] | (1u << 22);
    }
    return m->regs[off / 4u];
}

static void MockWrite(void *ctx, uint32_t off, uint32_t v)
{
    MOCK *m = ctx;
    if (off == 0x328u) {
        if (m->cmdCount < 8) m->cmds[m->cmdCount++] = v;
        if ((v & 0xFu) == 7u) m->vbvAtInit = m->regs[0x330u / 4u];
        return;
    }
    if (off == 0x32Cu) {        /* write 1 to clear */
        m->statusClears |= v;
        m->regs[off / 4u] &= ~v;
        return;
    }
    m->regs[off / 4u] = v;
}

static unsigned failures;
#define EXPECT_EQ(a, b) do { const unsigned long long _a = (a), _b = (b); \
    if (_a != _b) { printf("FAIL %s:%d: %s = 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); failures++; } } while (0)
#define R(off) (m.regs[(off) / 4u])

/* 720 x 480 main profile, a P picture; the MB layer starts at bit 45 of the picture. */
static void Make(SUNXI_VE_VC1_DESC *d, SUNXI_VE_VC1_EXTENTS *e)
{
    memset(d, 0, sizeof(*d));
    memset(e, 0, sizeof(*e));
    SUNXI_VE_VC1_PARAMS *p = &d->Vc1;
    p->WidthInMbs = 45; p->HeightInMbs = 30;
    p->Width = 720; p->Height = 480;
    p->Ephs = 0x8001u | (1u << 2);          /* MP, loop filter, EPTB bypass */
    p->PicCtrl = 1u;                        /* P */
    p->PicQp = 0x0000010Au;
    p->PicMv = 0x00013000u;
    p->IntenComp = 0x11223344u;
    p->Interlace = 0u;
    p->IcB0 = 0x55u; p->IcF0 = 0x66u;
    for (unsigned k = 0; k < 3; ++k) {
        p->Frames[k].LumaPhys = 0x50000000ull + 0x100000ull * k;
        p->Frames[k].ChromaPhys = p->Frames[k].LumaPhys + 0x60000u;
        e->Frames[k].Luma = 720u * 480u;
        e->Frames[k].Chroma = 720u * 480u / 2u;
    }
    p->Frames[1].LumaPhys = p->Frames[1].ChromaPhys = 0;    /* a P picture names its reference in BWD only */
    p->AuxPhys = 0x60000400u;
    e->Aux = 0x18000u;
    d->BitstreamPhys = 0x70000010u;
    d->BitstreamBytes = 4000u;
    d->Pitch = 720u;
    d->StartBit = 45u;
    e->Bitstream = 4000u + 64u;
}

static void TestProgramming(void)
{
    SUNXI_VE_VC1_DESC d;
    SUNXI_VE_VC1_EXTENTS e;
    Make(&d, &e);
    EXPECT_EQ(SunxiVeHwVc1CheckPicture(&d), SunxiVeSliceOk);
    EXPECT_EQ(SunxiVeHwVc1PictureFits(&d, &e), 1);

    MOCK m;
    memset(&m, 0, sizeof(m));
    m.regs[0x32Cu / 4u] = 7u;
    m.busyReads = 3u;
    SUNXI_VE_HW_IO io = { &m, MockRead, MockWrite };
    EXPECT_EQ(SunxiVeHwVc1StartPicture(&io, SUNXI_VE_QUIRK_MODE_BIT10, &d), 1);

    EXPECT_EQ(R(0x000), 0x00130402u);                       /* notes §1.2, the A7Z probe */
    EXPECT_EQ(R(0x0EC) & 0x70u, 0x40u);                     /* linear NV12 */
    EXPECT_EQ(R(0x0C4), 720u * 480u / 4u);
    EXPECT_EQ(R(0x0C8), 720u | (360u << 16));
    EXPECT_EQ(R(0x300), 0x8005u);
    EXPECT_EQ(R(0x304), 1u);
    EXPECT_EQ(R(0x308), 0x10Au);
    EXPECT_EQ(R(0x30C), 0x13000u);
    EXPECT_EQ(R(0x310), 0x11223344u);
    EXPECT_EQ(R(0x368), 0x55u);
    EXPECT_EQ(R(0x36C), 0x66u);
    EXPECT_EQ(R(0x318), 0u);
    EXPECT_EQ(R(0x31C), (45u << 8) | 30u);                  /* MB counts, not minus 1 */
    EXPECT_EQ(R(0x320), (720u << 16) | 480u);
    EXPECT_EQ(R(0x324), 0x407u);                            /* IRQs + mcri cache */
    EXPECT_EQ(R(0x340), 0x50000000u);                       /* current: luma at +0x40, chroma at +0x44 */
    EXPECT_EQ(R(0x344), 0x50060000u);
    EXPECT_EQ(R(0x348), 0x50000000u);                       /* no older anchor: the current picture */
    EXPECT_EQ(R(0x350), 0x50200000u);
    EXPECT_EQ(R(0x354), 0x50260000u);
    EXPECT_EQ(R(0x35C), 0x60004400u);                       /* DC/AC at aux + 16 KiB */
    EXPECT_EQ(R(0x360), 0x60000400u);                       /* bitplanes at aux */
    EXPECT_EQ(R(0x364), 0x60008400u);                       /* MV info at aux + 32 KiB */
    EXPECT_EQ(R(0x334), 40u);                               /* the byte of bit 45 */
    EXPECT_EQ(R(0x338), 4000u * 8u - 40u);
    EXPECT_EQ(R(0x33C), 0x70000010u + 4000u - 1u);          /* the last byte */
    EXPECT_EQ(m.vbvAtInit, 0x70000017u | (7u << 28));       /* nibble swap, valid/last/first before the VLD init */
    EXPECT_EQ(m.statusClears & 7u, 7u);
    EXPECT_EQ(m.cmdCount, 3u);
    EXPECT_EQ(m.cmds[0], 7u);                               /* init VLD */
    EXPECT_EQ(m.cmds[1], (5u << 8) | 2u);                   /* get the 5 bits left of the byte */
    EXPECT_EQ(m.cmds[2], 8u);                               /* decode */
    EXPECT_EQ(m.busyReads, 0u);

    /* byte-aligned MB layer: no bit-reader command */
    Make(&d, &e);
    d.StartBit = 64u;
    memset(&m, 0, sizeof(m));
    EXPECT_EQ(SunxiVeHwVc1StartPicture(&io, 0, &d), 1);
    EXPECT_EQ(R(0x000), 0x00130002u);
    EXPECT_EQ(m.cmdCount, 2u);
    EXPECT_EQ(m.cmds[1], 8u);

    /* a bit reader that never goes idle: no decode command */
    Make(&d, &e);
    memset(&m, 0, sizeof(m));
    m.busyReads = 100000u;
    EXPECT_EQ(SunxiVeHwVc1StartPicture(&io, 0, &d), 0);
    EXPECT_EQ(m.cmdCount, 2u);

    /* IRQ: acknowledged with what was set, interrupts off */
    memset(&m, 0, sizeof(m));
    m.regs[0x32Cu / 4u] = 0x00400001u;
    m.regs[0x324u / 4u] = 0x407u;
    EXPECT_EQ(SunxiVeHwVc1AckIrq(&io), 1u);
    EXPECT_EQ(m.statusClears, 1u);
    EXPECT_EQ(R(0x324), 0x400u);
    EXPECT_EQ(SunxiVeHwVc1AckIrq(&io), 0u);
}

static void TestChecks(void)
{
    SUNXI_VE_VC1_DESC d;
    SUNXI_VE_VC1_EXTENTS e;
#define REFUSE(stmt, want) do { Make(&d, &e); stmt; EXPECT_EQ(SunxiVeHwVc1CheckPicture(&d), want); } while (0)
    EXPECT_EQ(SunxiVeHwVc1CheckPicture(NULL), SunxiVeSliceBadArgument);
    REFUSE(d.Vc1.WidthInMbs = 0, SunxiVeSliceUnsupported);
    REFUSE(d.Vc1.WidthInMbs = 129, SunxiVeSliceUnsupported);
    REFUSE(d.Vc1.HeightInMbs = 0, SunxiVeSliceUnsupported);
    REFUSE(d.Vc1.Width = 721, SunxiVeSliceBadValue);
    REFUSE(d.Vc1.Width = 704, SunxiVeSliceBadValue);        /* a whole MB column short */
    REFUSE(d.Vc1.Height = 0, SunxiVeSliceBadValue);
    REFUSE(d.Vc1.Ephs = 0x20000u, SunxiVeSliceBadValue);
    REFUSE(d.Vc1.PicCtrl = 5u, SunxiVeSliceBadValue);
    REFUSE(d.BitstreamPhys = 0, SunxiVeSliceBadArgument);
    REFUSE(d.BitstreamBytes = 0, SunxiVeSliceBadArgument);
    REFUSE(d.BitstreamBytes = 16u * 1024u * 1024u + 1u, SunxiVeSliceBadArgument);
    REFUSE(d.StartBit = 4000u * 8u, SunxiVeSliceBadValue);
    REFUSE(d.BitstreamPhys = 0x70000018u, SunxiVeSliceBadAlignment);
    REFUSE(d.BitstreamPhys = 0xFFFFFF00u, SunxiVeSliceAddressAbove4G);
    REFUSE(d.Pitch = 712u, SunxiVeSliceBadValue);
    REFUSE(d.Pitch = 724u, SunxiVeSliceBadValue);
    REFUSE(d.Vc1.Frames[0].ChromaPhys = 0, SunxiVeSliceBadFrame);
    REFUSE(d.Vc1.Frames[0].LumaPhys = 0x50000100u, SunxiVeSliceBadAlignment);
    REFUSE(d.Vc1.Frames[2].LumaPhys = 0x100000000ull, SunxiVeSliceAddressAbove4G);
    REFUSE(d.Vc1.Frames[0].LumaPhys = 0, SunxiVeSliceBadFrame);
    REFUSE(d.Vc1.Frames[2].LumaPhys = 0, SunxiVeSliceBadFrame);                 /* P without its reference */
    REFUSE((d.Vc1.PicCtrl = 2u), SunxiVeSliceBadFrame);                         /* B without the past one */
    REFUSE((d.Vc1.PicCtrl = 0u, d.Vc1.Frames[2].LumaPhys = 0), SunxiVeSliceOk); /* I needs none */
    REFUSE(d.Vc1.AuxPhys = 0, SunxiVeSliceBadArgument);
    REFUSE(d.Vc1.AuxPhys = 0x60000200u, SunxiVeSliceBadAlignment);
    REFUSE(d.Vc1.AuxPhys = 0xFFFF0000u, SunxiVeSliceAddressAbove4G);
#undef REFUSE

    Make(&d, &e);
    e.Bitstream = 4000u;
    EXPECT_EQ(SunxiVeHwVc1PictureFits(&d, &e), 0);
    Make(&d, &e);
    e.Frames[2].Chroma = 720u * 480u / 2u - 1u;
    EXPECT_EQ(SunxiVeHwVc1PictureFits(&d, &e), 0);
    Make(&d, &e);
    e.Frames[1].Luma = 0;                                   /* unused slot: not checked */
    EXPECT_EQ(SunxiVeHwVc1PictureFits(&d, &e), 1);
    Make(&d, &e);
    e.Aux = 0x17FFFu;
    EXPECT_EQ(SunxiVeHwVc1PictureFits(&d, &e), 0);
}

int main(void)
{
    TestProgramming();
    TestChecks();
    if (failures) {
        printf("test_ve_hw_vc1: %u failure(s)\n", failures);
        return 1;
    }
    printf("test_ve_hw_vc1: all passed\n");
    return 0;
}
