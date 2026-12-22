/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of the H.264 encoder register layer (ve_hw_enc.c) against a model
 * of the register file: the bit writer protocol (ready bit, data then
 * trigger), SPS / PPS parsed back with an independent Exp-Golomb reader, the
 * register values of one IDR picture against ve_hw_enc.h / the vendor notes
 * (literal offsets here), the start written last, and every refusal.
 *
 *   cc -std=c11 -Wall -Wextra -Werror ve_hw_enc.c test_ve_hw_enc.c -o t && ./t [headers.h264]
 *
 * With an argument the 1920x1080 headers are written to that file, for an
 * outside parser (ffmpeg -bsf:v trace_headers).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ve_hw_enc.h"

typedef struct {
    uint32_t regs[0x400];
    uint8_t  bs[256];
    uint32_t bsBits;
    bool     notReady;
    unsigned dataWrites, putTriggers;
    bool     dataPending;
    bool     protocolError;
    uint32_t lastOffset;
    unsigned writesAfterStart;
    bool     started;
    uint32_t eptbAtFirstPut;
    bool     sawPut;
} MOCK;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK *m = ctx;
    if (off == 0xB1Cu) return m->regs[off / 4u] | (m->notReady ? 0u : (1u << 9));
    return m->regs[off / 4u];
}

static void PutStreamBits(MOCK *m, uint32_t value, uint32_t n)
{
    for (uint32_t i = n; i-- > 0;) {
        if (m->bsBits >= sizeof(m->bs) * 8u) { m->protocolError = true; return; }
        if ((value >> i) & 1u) m->bs[m->bsBits / 8u] |= (uint8_t)(0x80u >> (m->bsBits % 8u));
        m->bsBits++;
    }
}

static void MockWrite(void *ctx, uint32_t off, uint32_t v)
{
    MOCK *m = ctx;
    if (m->started) m->writesAfterStart++;
    m->lastOffset = off;
    if (off == 0xB20u) { m->dataWrites++; m->dataPending = true; }
    if (off == 0xB18u && (v & 0xFu) == 1u) {
        if (!m->dataPending) m->protocolError = true;
        if (!m->sawPut) { m->sawPut = true; m->eptbAtFirstPut = m->regs[0xB04u / 4u] >> 31; }
        m->putTriggers++;
        m->dataPending = false;
        const uint32_t n = (v >> 8) & 0x3Fu;
        PutStreamBits(m, m->regs[0xB20u / 4u], n == 0u ? 64u : n);
    }
    if (off == 0xB18u && v == 8u) m->started = true;
    m->regs[off / 4u] = v;
}

/* ---- independent bit reader ---------------------------------------------- */
typedef struct { const uint8_t *p; uint32_t n, pos; bool bad; } RD;
static uint32_t U(RD *r, uint32_t n)
{
    uint32_t v = 0;
    while (n--) {
        if (r->pos >= r->n * 8u) { r->bad = true; return 0; }
        v = (v << 1) | ((r->p[r->pos / 8u] >> (7u - r->pos % 8u)) & 1u);
        r->pos++;
    }
    return v;
}
static uint32_t Ue(RD *r)
{
    uint32_t z = 0;
    while (U(r, 1) == 0u) { if (r->bad || ++z > 31u) { r->bad = true; return 0; } }
    return ((1u << z) - 1u) + U(r, z);
}
static int32_t Se(RD *r) { uint32_t k = Ue(r); return (k & 1u) ? (int32_t)((k + 1u) / 2u) : -(int32_t)(k / 2u); }

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static SUNXI_VE_HW_IO IoFor(MOCK *m) { SUNXI_VE_HW_IO io = { m, MockRead, MockWrite }; return io; }

static void CheckRbspEnd(RD *r)
{
    CHECK(U(r, 1) == 1u);                       /* rbsp_stop_one_bit */
    while (r->pos % 8u) CHECK(U(r, 1) == 0u);
}

static void TestHeaders(const char *dump)
{
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = IoFor(m);
    SUNXI_VE_ENC_SEQ s = { 1920, 1080, 77, 40, 30, true };
    const uint32_t bytes = SunxiVeEncWriteHeaders(&io, &s, 0x40000000ull, 0x40100000ull);

    CHECK(bytes * 8u == m->bsBits);
    CHECK(!m->protocolError);
    CHECK(m->dataWrites == m->putTriggers);
    CHECK(m->eptbAtFirstPut == 1u);             /* emulation prevention off for start codes */
    CHECK(m->regs[0xB80u / 4u] == 0x400000u && m->regs[0xB84u / 4u] == 0x400fffu);
    CHECK(m->regs[0xB88u / 4u] == 0u);
    CHECK(m->lastOffset == 0xB18u && m->regs[0xB18u / 4u] == 2u);  /* flush last */

    RD r = { m->bs, bytes, 0, false };
    CHECK(U(&r, 32) == 1u && U(&r, 8) == 0x67u);
    CHECK(U(&r, 8) == 77u); CHECK(U(&r, 8) == 0u); CHECK(U(&r, 8) == 40u);
    CHECK(Ue(&r) == 0u); CHECK(Ue(&r) == 0u); CHECK(Ue(&r) == 0u); CHECK(Ue(&r) == 0u);
    CHECK(Ue(&r) == 1u); CHECK(U(&r, 1) == 0u);
    CHECK(Ue(&r) == 119u); CHECK(Ue(&r) == 67u);           /* 120 x 68 MBs */
    CHECK(U(&r, 1) == 1u); CHECK(U(&r, 1) == 1u);
    CHECK(U(&r, 1) == 1u);                                  /* cropping 1088 -> 1080 */
    CHECK(Ue(&r) == 0u); CHECK(Ue(&r) == 0u); CHECK(Ue(&r) == 0u); CHECK(Ue(&r) == 4u);
    CHECK(U(&r, 1) == 0u);
    CheckRbspEnd(&r);
    CHECK(U(&r, 32) == 1u && U(&r, 8) == 0x68u);
    CHECK(Ue(&r) == 0u); CHECK(Ue(&r) == 0u);
    CHECK(U(&r, 1) == 1u); CHECK(U(&r, 1) == 0u);
    CHECK(Ue(&r) == 0u); CHECK(Ue(&r) == 0u); CHECK(Ue(&r) == 0u);
    CHECK(U(&r, 1) == 0u); CHECK(U(&r, 2) == 0u);
    CHECK(Se(&r) == 0); CHECK(Se(&r) == 0); CHECK(Se(&r) == 0);
    CHECK(U(&r, 1) == 1u); CHECK(U(&r, 1) == 0u); CHECK(U(&r, 1) == 0u);
    CheckRbspEnd(&r);
    CHECK(!r.bad && r.pos == bytes * 8u);

    if (dump) {
        FILE *f = fopen(dump, "wb");
        if (f) { fwrite(m->bs, 1, bytes, f); fclose(f); } else { CHECK(f != NULL); }
    }

    /* Low QP still uses a PPS base of 26; no crop at 1280x720. */
    memset(m, 0, sizeof(*m));
    SUNXI_VE_ENC_SEQ s2 = { 1280, 720, 66, 31, 10, false };
    const uint32_t b2 = SunxiVeEncWriteHeaders(&io, &s2, 0x40000000ull, 0x40001000ull);
    RD r2 = { m->bs, b2, 0, false };
    U(&r2, 40); CHECK(U(&r2, 8) == 66u); U(&r2, 16);
    for (int i = 0; i < 4; i++) Ue(&r2);
    CHECK(Ue(&r2) == 1u); U(&r2, 1);
    CHECK(Ue(&r2) == 79u); CHECK(Ue(&r2) == 44u);
    U(&r2, 2); CHECK(U(&r2, 1) == 0u);          /* no cropping */
    U(&r2, 1); CheckRbspEnd(&r2);
    U(&r2, 40); Ue(&r2); Ue(&r2); CHECK(U(&r2, 1) == 0u); U(&r2, 1);
    Ue(&r2); Ue(&r2); Ue(&r2); U(&r2, 3);
    CHECK(Se(&r2) == 0);
    CHECK(!r2.bad);

    /* Bit writer never ready: fail, no flush. */
    memset(m, 0, sizeof(*m));
    m->notReady = true;
    CHECK(SunxiVeEncWriteHeaders(&io, &s, 0x40000000ull, 0x40100000ull) == 0u);
    CHECK(m->putTriggers == 0u && m->regs[0xB18u / 4u] != 2u);
    free(m);
}

static SUNXI_VE_ENC_PICTURE GoodFrame(void)
{
    SUNXI_VE_ENC_PICTURE f;
    memset(&f, 0, sizeof(f));
    f.Seq = (SUNXI_VE_ENC_SEQ){ 1920, 1080, 77, 40, 30, false };
    f.LumaStride = 1920;
    f.SrcY = 0x50000000ull; f.SrcC = 0x501FE000ull;
    f.RecY = 0x51000000ull; f.RecC = 0x511FE000ull;
    f.Side = 0x52000000ull; f.Line0 = 0x52100000ull; f.Line1 = 0;
    f.BsStart = 0x53000000ull; f.BsEnd = 0x53800000ull; f.BsOffset = 32;
    return f;
}

static void TestIFrame(void)
{
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = IoFor(m);
    SUNXI_VE_ENC_PICTURE f = GoodFrame();
    m->regs[0x800u / 4u] = 0x41u;               /* unrelated top bits survive */
    m->regs[0xB1Cu / 4u] = 0x5u;
    /* An earlier HEVC job may have left its own work buffer in +0x60.
     * This descriptor does not request statistics. */
    m->regs[0xB60u / 4u] = 0x123450u;

    CHECK(SunxiVeEncStartPicture(&io, &f));
    CHECK(m->regs[0x800u / 4u] == 0x81u);
    CHECK(m->regs[0xA00u / 4u] == ((240u << 16) | 135u));
    CHECK(m->regs[0xA04u / 4u] == 0x00780078u);
    CHECK((m->regs[0xA08u / 4u] >> 27) == 0u);
    CHECK(m->regs[0xA14u / 4u] == 120u);
    CHECK(m->regs[0xA2Cu / 4u] == ((135u << 16) | 240u));
    CHECK(m->regs[0xA78u / 4u] == 0x50000000u && m->regs[0xA7Cu / 4u] == 0x501FE000u);
    CHECK(m->regs[0xB14u / 4u] == 0xFu);
    CHECK(m->regs[0xB80u / 4u] == 0x530000u && m->regs[0xB84u / 4u] == 0x537fffu);
    CHECK(m->regs[0xB88u / 4u] == 256u);
    CHECK(m->regs[0xB8Cu / 4u] == (0x00800000u << 3));   /* the buffer, in bits */
    CHECK(m->regs[0xB78u / 4u] == 0x510000u && m->regs[0xB7Cu / 4u] == 0x511FE0u);
    CHECK(m->regs[0xBA0u / 4u] == 0x510000u && m->regs[0xBB4u / 4u] == 0x511FE0u);
    CHECK(m->regs[0xBB8u / 4u] == 0x520000u && m->regs[0xBBCu / 4u] == 0x520000u);
    CHECK(m->regs[0xBC0u / 4u] == 0x521000u && m->regs[0xBC4u / 4u] == 0u);
    const uint32_t p0 = m->regs[0xB04u / 4u];
    CHECK((p0 & 0x3u) == 0u && (p0 & 0x10u) == 0u);   /* frame, I slice */
    CHECK((p0 >> 29) & 1u); CHECK(!((p0 >> 31) & 1u)); CHECK(!((p0 >> 8) & 1u));
    const uint32_t p1 = m->regs[0xB08u / 4u];
    CHECK((p1 & 0x3Fu) == 30u && ((p1 >> 27) & 1u));
    const uint32_t p2 = m->regs[0xB0Cu / 4u];
    CHECK(((p2 >> 8) & 0xFFu) == 68u && ((p2 >> 27) & 3u) == 3u);
    CHECK(m->regs[0xB10u / 4u] == (1u << 16));
    CHECK(m->lastOffset == 0xB18u && m->regs[0xB18u / 4u] == 8u);
    CHECK(m->writesAfterStart == 0u);           /* the start is the last write */
    CHECK(m->regs[0xB60/4] == 0u);
    CHECK(m->regs[0xB2C/4] == 0x20001900u);
    CHECK(SUNXI_VE_AVC_MV_INFO_BYTES(320u,240u) == 2400u);
    CHECK(SUNXI_VE_AVC_MV_INFO_BYTES(3840u,2160u) == 259200u);
    f.MvInfo = 0x57000000u;
    CHECK(SunxiVeEncStartPicture(&io, &f));
    CHECK(m->regs[0xB60/4] == 0x570000u && !(m->regs[0xB10/4] & (1u << 16)));

    /* Interrupt acknowledge writes back the set bits. */
    m->regs[0xB1Cu / 4u] = 0x3u; m->notReady = true;
    CHECK(SunxiVeEncAckIrq(&io) == 0x3u);
    CHECK(m->regs[0xB1Cu / 4u] == 0x3u && m->lastOffset == 0xB1Cu);
    m->regs[0xB90u / 4u] = 8000u;
    CHECK(SunxiVeEncBitstreamBytes(&io) == 1000u);

    /* CABAC sets the entropy bit; wide pictures need Line1. */
    memset(m, 0, sizeof(*m));
    f = GoodFrame();
    f.KeepReference = true;
    const uint32_t widths[] = { 320, 768, 770, 1536, 1538, 1920 };
    const uint32_t units[] = { 1, 1, 2, 2, 3, 3 };
    for (unsigned i=0; i<sizeof(widths)/sizeof(widths[0]); ++i) {
        f.Seq.Width=widths[i];
        CHECK(SunxiVeEncStartPicture(&io,&f));
        CHECK(((m->regs[0xB08/4]>>10)&15u)==units[i]);
    }
    f.Predicted = true;
    f.BsOffset = 0;
    f.FrameNum = 1;
    CHECK(!SunxiVeEncPictureValid(&f));
    f.RefIsIntra = true;
    f.RefY = 0x55000000; f.RefC = 0x551fe000; f.RefSide = 0x56000000;
    m->regs[0xB10u / 4u] = 0u;
    m->regs[0xB2Cu / 4u] = 0x90066666u;
    CHECK(SunxiVeEncStartPicture(&io, &f));
    CHECK(m->regs[0xB2C/4] == 0x20001900u);
    CHECK(m->regs[0xB10u / 4u] == (1u << 16));
    CHECK(m->regs[0xBA0/4] == 0x550000 && m->regs[0xBB0/4] == 0x510000);
    CHECK(m->regs[0xBB8/4] == 0x560000 && m->regs[0xBBC/4] == 0x520000);
    CHECK(((m->regs[0xB08/4]>>10)&15u)==3u);
    CHECK((m->regs[0xB04/4]&0x0f000010u)==0x01000010u);
    CHECK((m->regs[0xB0C/4]&0x98ff0000u)==0x90020000u);
    f.FrameNum=16;
    CHECK(!SunxiVeEncPictureValid(&f));
    f.FrameNum=0; f.RefIsIntra=false;
    CHECK(SunxiVeEncStartPicture(&io, &f));
    CHECK((m->regs[0xB0C/4]&0x98ff0000u)==0x10000000u);
    f.RefSide=f.Side;
    CHECK(!SunxiVeEncPictureValid(&f));
    uint8_t pFrame[]={0,0,0,1,0x41,0x9a,0x25,0x8f,0xab};
    CHECK(!SunxiVeEncFixPHeader(pFrame,7,1));
    CHECK(!SunxiVeEncFixPHeader(pFrame,sizeof(pFrame),2));
    CHECK(SunxiVeEncFixPHeader(pFrame,sizeof(pFrame),1));
    CHECK(pFrame[5]==0xe2 && pFrame[6]==0x5a && pFrame[7]==0xbf && pFrame[8]==0xab);
    for (unsigned n = 0; n < 16; ++n) {
        unsigned order = n*16u + (2u*n % 16u);
        uint8_t nal[] = {0,0,0,1,0x41,(uint8_t)(0x9a | (order >> 7)),
                         (uint8_t)(1 | (order << 1)),0x88,0xaa,0xbb};
        CHECK(SunxiVeEncFixPHeader(nal,sizeof(nal),(uint8_t)n));
        CHECK((nal[5] >> 5) == 7);
        CHECK((((nal[5]&31u) << 3) | (nal[6] >> 5)) == order);
        CHECK((nal[6]&31u) == 0x1a && nal[7]==0xb8 && nal[8]==0xaa && nal[9]==0xbb);
        CHECK(!SunxiVeEncFixPHeader(nal,sizeof(nal),(uint8_t)n));
    }
    CHECK(SunxiVeEncLengthValid(88,0,11));
    CHECK(!SunxiVeEncLengthValid(0,0,11));

    f = GoodFrame(); f.Seq.Cabac = true;
    CHECK(SunxiVeEncStartPicture(&io, &f));
    CHECK((m->regs[0xB04u / 4u] >> 8) & 1u);
    f = GoodFrame(); f.Seq.Width = 3840; f.Seq.Height = 2160; f.LumaStride = 3840;
    CHECK(!SunxiVeEncPictureValid(&f));
    f.Line1 = 0x52200000ull;
    CHECK(SunxiVeEncPictureValid(&f));
    free(m);
}

static void TestRefusals(void)
{
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = IoFor(m);
    SUNXI_VE_ENC_PICTURE f;
#define REFUSE(stmt) do { f = GoodFrame(); stmt; memset(m, 0, sizeof(*m)); \
    CHECK(!SunxiVeEncStartPicture(&io, &f)); CHECK(m->regs[0xB18u / 4u] == 0u); } while (0)
    REFUSE(f.Seq.Width = 8);
    REFUSE(f.Seq.Width = 4112);
    REFUSE(f.Seq.Height = 1081);
    REFUSE(f.Seq.ProfileIdc = 110);
    REFUSE(f.Seq.ProfileIdc = 66; f.Seq.Cabac = true);
    REFUSE(f.Seq.InitQp = 52);
    REFUSE(f.Seq.LevelIdc = 0);
    REFUSE(f.LumaStride = 1912);
    REFUSE(f.LumaStride = 1928);
    REFUSE(f.LumaStride = 16384);
    REFUSE(f.SrcY = 0);
    REFUSE(f.SrcC = 0x501FE008ull);
    REFUSE(f.RecY = 0x51000080ull);
    REFUSE(f.RecC = 0x100000000ull);
    REFUSE(f.Side = 0);
    REFUSE(f.Line0 = 0x52100010ull);
    REFUSE(f.Line1 = 0x52200001ull);
    REFUSE(f.MvInfo = 0x57000001u);
    REFUSE(f.MvInfo = 0xffffff00u);
    REFUSE(f.BsEnd = f.BsStart);
    REFUSE(f.BsStart += 16);
    REFUSE(f.BsEnd -= 16);
    REFUSE(f.BsEnd = f.BsStart + 0x2000000u);
    REFUSE(f.BsEnd = 0x100000001ull);
    REFUSE(f.BsOffset = 0x800000u);
#undef REFUSE
    SUNXI_VE_ENC_SEQ s = { 1920, 1080, 77, 40, 30, false };
    CHECK(SunxiVeEncWriteHeaders(&io, &s, 0x40000000ull, 0x40000020ull) == 0u);
    CHECK(SunxiVeEncWriteHeaders(&io, &s, 0x40000008ull, 0x40100000ull) == 0u);
    CHECK(SunxiVeEncWriteHeaders(NULL, &s, 0x40000000ull, 0x40100000ull) == 0u);
    CHECK(SunxiVeEncWriteHeaders(&io, NULL, 0x40000000ull, 0x40100000ull) == 0u);
    CHECK(!SunxiVeEncStartPicture(NULL, &f));
    CHECK(SunxiVeEncAckIrq(NULL) == 0u);
    free(m);
}

static void TestInput(void)
{
    CHECK(SUNXI_VE_AVC_REC_Y_BYTES(3840, 2160) == 3840 * 2176);
    CHECK(SUNXI_VE_AVC_REC_C_BYTES(3840, 2160) == 3840 * 1088);
    CHECK(SUNXI_VE_AVC_REC_Y_BYTES(1920, 1088) == 1920 * 1152);
    CHECK(SUNXI_VE_AVC_REC_C_BYTES(1920, 1088) == 1920 * 576);
    CHECK(SUNXI_VE_AVC_REC_Y_BYTES(318, 192) == 320 * 256);
    CHECK(SUNXI_VE_AVC_SIDE_BYTES(318, 178) == 96 * 33);
    CHECK(SUNXI_VE_AVC_SIDE_BYTES(320, 240) == 96 * 39);
    CHECK(SUNXI_VE_AVC_SIDE_BYTES(512, 432) == 96 * 63);
    CHECK(SUNXI_VE_AVC_SIDE_BYTES(514, 432) == 160 * 63);
    CHECK(SUNXI_VE_AVC_SIDE_BYTES(768, 432) == 160 * 63);
    CHECK(SUNXI_VE_AVC_SIDE_BYTES(770, 432) == 192 * 63);
    CHECK(SUNXI_VE_AVC_SIDE_BYTES(1280, 720) == 256 * 99);
    CHECK(SUNXI_VE_AVC_SIDE_BYTES(1920, 1080) == 352 * 145);
    CHECK(SUNXI_VE_AVC_SIDE_BYTES(3840, 2160) == 672 * 279);
    uint8_t pixels[20 * 27], packed[32 * 48];
    for (unsigned i = 0; i < sizeof(pixels); ++i) pixels[i] = (uint8_t)i;
    memset(packed, 0x7f, sizeof(packed));
    CHECK(SunxiVeEncPackNv12(packed, sizeof(packed), pixels, sizeof(pixels), 18, 18, 20));
    for (unsigned y = 0; y < 48; ++y) {
        const unsigned row = y < 32 ? (y < 18 ? y : 17) : (y < 41 ? y - 32 + 18 : 26);
        for (unsigned x = 0; x < 32; ++x) {
            const unsigned col = x < 18 ? x : (y < 32 ? 17 : 16 + x % 2);
            CHECK(packed[y * 32 + x] == pixels[row * 20 + col]);
        }
    }
    CHECK(!SunxiVeEncPackNv12(packed, sizeof(packed) - 1, pixels, sizeof(pixels), 18, 18, 20));
    CHECK(!SunxiVeEncPackNv12(packed, sizeof(packed), pixels, sizeof(pixels) - 1, 18, 18, 20));
    CHECK(!SunxiVeEncPackNv12(packed, sizeof(packed), pixels, sizeof(pixels), 18, 18, UINT32_MAX));
    CHECK(!SunxiVeEncPackNv12(packed, sizeof(packed), pixels, sizeof(pixels), 19, 18, 20));
    CHECK(!SunxiVeEncPackNv12(packed, sizeof(packed), pixels, sizeof(pixels), 18, 18, 17));
    CHECK(SunxiVeEncPackNv12(packed, sizeof(packed), packed, sizeof(packed), 18, 18, 32));
    CHECK(SunxiVeEncLengthValid(1056, 21, 132));
    CHECK(!SunxiVeEncLengthValid(1056, 21, 131));
    CHECK(!SunxiVeEncLengthValid(1055, 21, 132));
    CHECK(!SunxiVeEncLengthValid(168, 21, 132));
    CHECK(!SunxiVeEncLengthValid(160, 21, 132));
    MOCK *m = calloc(1, sizeof(*m));
    SUNXI_VE_HW_IO io = IoFor(m);
    SUNXI_VE_ENC_SEQ s = {3840, 2160, 100, 51, 26, true};
    uint32_t n = SunxiVeEncWriteHeaders(&io, &s, 0x50000000, 0x50100000);
    RD r = {m->bs, n, 40, false};
    CHECK(U(&r, 8) == 100 && U(&r, 8) == 0 && U(&r, 8) == 51);
    CHECK(Ue(&r) == 0 && Ue(&r) == 1 && Ue(&r) == 0 && Ue(&r) == 0);
    CHECK(U(&r, 2) == 0 && !r.bad);
    free(m);
}

int main(int argc, char **argv)
{
    TestHeaders(argc > 1 ? argv[1] : NULL);
    TestIFrame();
    TestRefusals();
    TestInput();
    if (failures) { printf("ve_hw_enc: %d failure(s)\n", failures); return 1; }
    printf("ve_hw_enc: all tests passed\n");
    return 0;
}
