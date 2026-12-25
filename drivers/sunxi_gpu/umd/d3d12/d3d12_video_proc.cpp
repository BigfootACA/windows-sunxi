/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * d3d12_video_proc.cpp - ID3D12VideoProcessCommandList::ProcessFrames: scaling, colour conversion,
 * rotation / flip, bob de-interlacing and blending of up to two streams, on the CPU.
 */
#include "d3d12_internal.h"

namespace sunxi_d3d12 {

/* ---------- Colour spaces ---------- */

struct ColourInfo {
    bool  Known;
    bool  Yuv;
    bool  Full;
    UINT  Primaries; /* 0: BT.601 / BT.709, 1: BT.2020 */
    UINT  Transfer;  /* 0: gamma 2.2 / 2.4, 1: linear, 2: PQ, 3: HLG */
    float Kr, Kb;
};

static ColourInfo DescribeColourSpace(DXGI_COLOR_SPACE_TYPE cs)
{
    constexpr float R601 = 0.299f, B601 = 0.114f, R709 = 0.2126f, B709 = 0.0722f, R2020 = 0.2627f, B2020 = 0.0593f;
    switch (cs) {
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:           return { true, false, true,  0u, 0u, 0.0f, 0.0f };
    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:           return { true, false, true,  0u, 1u, 0.0f, 0.0f };
    case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709:         return { true, false, false, 0u, 0u, 0.0f, 0.0f };
    case DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P2020:        return { true, false, false, 1u, 0u, 0.0f, 0.0f };
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:          return { true, false, true,  1u, 0u, 0.0f, 0.0f };
    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:        return { true, false, true,  1u, 2u, 0.0f, 0.0f };
    case DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020:      return { true, false, false, 1u, 2u, 0.0f, 0.0f };
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_NONE_P709_X601:
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601:         return { true, true,  true,  0u, 0u, R601, B601 };
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601:       return { true, true,  false, 0u, 0u, R601, B601 };
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709:       return { true, true,  false, 0u, 0u, R709, B709 };
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709:         return { true, true,  true,  0u, 0u, R709, B709 };
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020:
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_TOPLEFT_P2020:   return { true, true,  false, 1u, 0u, R2020, B2020 };
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020:        return { true, true,  true,  1u, 0u, R2020, B2020 };
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020:
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020: return { true, true,  false, 1u, 2u, R2020, B2020 };
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020:  return { true, true,  false, 1u, 3u, R2020, B2020 };
    case DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020:    return { true, true,  true,  1u, 3u, R2020, B2020 };
    default:                                                return {};
    }
}

static bool IsPlanar(DXGI_FORMAT f) { return f == DXGI_FORMAT_NV12 || f == DXGI_FORMAT_P010; }

static bool IsProcessFormat(DXGI_FORMAT f)
{
    return IsPlanar(f) || f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_R10G10B10A2_UNORM;
}

/* No tone or gamut mapping: both sides need the same primaries and transfer function. */
bool IsVideoProcessSupported(DXGI_FORMAT inFmt, DXGI_COLOR_SPACE_TYPE inCs, DXGI_FORMAT outFmt, DXGI_COLOR_SPACE_TYPE outCs)
{
    const ColourInfo in = DescribeColourSpace(inCs), out = DescribeColourSpace(outCs);
    return IsProcessFormat(inFmt) && IsProcessFormat(outFmt) && in.Known && out.Known &&
           in.Yuv == IsPlanar(inFmt) && out.Yuv == IsPlanar(outFmt) &&
           in.Primaries == out.Primaries && in.Transfer == out.Transfer;
}

/* out = M * in + Off, colours as code / largest code, in the order Y U V or R G B */
struct ColourMatrix {
    float M[3][3];
    float Off[3];
};

/* value = (code - Zero[i]) * Gain[i]; codes and values from 0 to 1, U and V around 0 */
static void CodeRange(const ColourInfo &c, bool tenBit, float zero[3], float gain[3])
{
    const float top = tenBit ? 1023.0f : 255.0f, unit = tenBit ? 4.0f : 1.0f;
    for (int i = 0; i < 3; ++i) {
        const bool chroma = c.Yuv && i != 0;
        zero[i] = chroma ? 128.0f * unit / top : c.Full ? 0.0f : 16.0f * unit / top;
        gain[i] = c.Full ? 1.0f : top / ((chroma ? 224.0f : 219.0f) * unit);
    }
}

static ColourMatrix MakeColourMatrix(const ColourInfo &in, bool in10, const ColourInfo &out, bool out10)
{
    float toRgb[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
    float fromRgb[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
    if (in.Yuv) {
        const float kg = 1.0f - in.Kr - in.Kb;
        const float m[3][3] = {
            { 1.0f, 0.0f, 2.0f * (1.0f - in.Kr) },
            { 1.0f, -2.0f * (1.0f - in.Kb) * in.Kb / kg, -2.0f * (1.0f - in.Kr) * in.Kr / kg },
            { 1.0f, 2.0f * (1.0f - in.Kb), 0.0f } };
        memcpy(toRgb, m, sizeof(m));
    }
    if (out.Yuv) {
        const float kg = 1.0f - out.Kr - out.Kb, u = 0.5f / (1.0f - out.Kb), v = 0.5f / (1.0f - out.Kr);
        const float m[3][3] = {
            { out.Kr, kg, out.Kb },
            { -out.Kr * u, -kg * u, 0.5f },
            { 0.5f, -kg * v, -out.Kb * v } };
        memcpy(fromRgb, m, sizeof(m));
    }
    float inZero[3], inGain[3], outZero[3], outGain[3];
    CodeRange(in, in10, inZero, inGain);
    CodeRange(out, out10, outZero, outGain);
    ColourMatrix r = {};
    for (int i = 0; i < 3; ++i) {
        r.Off[i] = outZero[i];
        for (int j = 0; j < 3; ++j) {
            float s = 0.0f;
            for (int k = 0; k < 3; ++k) s += fromRgb[i][k] * toRgb[k][j];
            r.M[i][j] = s * inGain[j] / outGain[i];
            r.Off[i] -= r.M[i][j] * inZero[j];
        }
    }
    return r;
}

/* ---------- Surfaces ---------- */

struct Surface {
    BYTE       *Base; /* luma or packed pixels */
    BYTE       *Chroma;
    UINT        Pitch;
    int         Width, Height;
    DXGI_FORMAT Format;
};

static bool OpenSurface(const GpuUmdResource *r, UINT subres, Surface *s)
{
    if (!r || !r->CpuBase || !r->Width || !r->Height || !IsProcessFormat(r->Format)) return false;
    *s = {};
    s->Format = r->Format;
    auto *base = static_cast<BYTE *>(r->CpuBase);
    if (IsPlanar(r->Format)) {
        const UINT mips = r->MipLevels ? r->MipLevels : 1u, arr = r->DepthOrArraySize ? r->DepthOrArraySize : 1u;
        const UINT slice = (subres / mips) % arr;
        s->Pitch = (r->Width * (r->Format == DXGI_FORMAT_P010 ? 2u : 1u) + 255u) & ~255u;
        const UINT64 luma = static_cast<UINT64>(s->Pitch) * r->Height;
        const UINT64 frame = luma + static_cast<UINT64>(s->Pitch) * ((r->Height + 1u) / 2u);
        if ((slice + 1u) * frame > r->AllocBytes) return false;
        s->Base = base + slice * frame;
        s->Chroma = s->Base + luma;
        s->Width = static_cast<int>(r->Width);
        s->Height = static_cast<int>(r->Height);
        return true;
    }
    const GpuSubresLayout l = CalcResourceSubresLayout(r, subres);
    if (!l.Width || !l.Height || l.Offset + static_cast<UINT64>(l.RowPitch) * l.Height > r->AllocBytes) return false;
    s->Base = base + l.Offset;
    s->Pitch = l.RowPitch;
    s->Width = static_cast<int>(l.Width);
    s->Height = static_cast<int>(l.Height);
    return true;
}

static inline int ClampInt(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float Clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }
static inline int FloorInt(float v) { const int i = static_cast<int>(v); return static_cast<float>(i) > v ? i - 1 : i; }

struct Pixel { float C[4]; };

static inline Pixel LoadPacked(const Surface &s, int x, int y)
{
    UINT32 p;
    memcpy(&p, s.Base + static_cast<SIZE_T>(s.Pitch) * static_cast<UINT>(y) + static_cast<UINT>(x) * 4u, 4u);
    const auto c8 = [p](UINT shift) { return static_cast<float>((p >> shift) & 0xFFu) * (1.0f / 255.0f); };
    const auto c10 = [p](UINT shift) { return static_cast<float>((p >> shift) & 0x3FFu) * (1.0f / 1023.0f); };
    switch (s.Format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:    return { { c8(0), c8(8), c8(16), c8(24) } };
    case DXGI_FORMAT_B8G8R8X8_UNORM:    return { { c8(16), c8(8), c8(0), 1.0f } };
    case DXGI_FORMAT_R10G10B10A2_UNORM: return { { c10(0), c10(10), c10(20), static_cast<float>(p >> 30) * (1.0f / 3.0f) } };
    default:                            return { { c8(16), c8(8), c8(0), c8(24) } };
    }
}

/* index counts samples: a U or a V is one */
static inline float LoadSample(const BYTE *row, int index, bool wide)
{
    if (!wide) return static_cast<float>(row[index]) * (1.0f / 255.0f);
    UINT16 v;
    memcpy(&v, row + static_cast<UINT>(index) * 2u, 2u);
    return static_cast<float>(v >> 6) * (1.0f / 1023.0f);
}

/* Rows of the picture or, field 1 / 2, of its top / bottom field. */
struct RowMap {
    int Count, Step, First;
    int operator()(int y) const { return ClampInt(y, 0, Count - 1) * Step + First; }
};

static RowMap MakeRowMap(int height, UINT field)
{
    if (field == 0u || height < 2) return { height, 1, 0 };
    const int first = field == 2u ? 1 : 0;
    return { (height - first + 1) / 2, 2, first };
}

struct Tap { int A, B; float F; };
static inline Tap MakeTap(float pos) { const int i = FloorInt(pos); return { i, i + 1, pos - static_cast<float>(i) }; }
static inline float Mix(float a, float b, float f) { return a + (b - a) * f; }

/* x, y: the position in the surface, pixel centres at .5 */
static Pixel SampleSurface(const Surface &s, float x, float y, UINT field)
{
    const RowMap rows = MakeRowMap(s.Height, field);
    /* the centre of row n of a field lies at n * 2 + first + .5 of the picture */
    const float ry = rows.Step == 1 ? y - 0.5f : (y - 0.5f - static_cast<float>(rows.First)) * 0.5f;
    const Tap tx = MakeTap(x - 0.5f), ty = MakeTap(ry);
    const int x0 = ClampInt(tx.A, 0, s.Width - 1), x1 = ClampInt(tx.B, 0, s.Width - 1);
    if (!IsPlanar(s.Format)) {
        const Pixel a = LoadPacked(s, x0, rows(ty.A)), b = LoadPacked(s, x1, rows(ty.A));
        const Pixel c = LoadPacked(s, x0, rows(ty.B)), d = LoadPacked(s, x1, rows(ty.B));
        Pixel r;
        for (int i = 0; i < 4; ++i) r.C[i] = Mix(Mix(a.C[i], b.C[i], tx.F), Mix(c.C[i], d.C[i], tx.F), ty.F);
        return r;
    }
    const bool wide = s.Format == DXGI_FORMAT_P010;
    const BYTE *l0 = s.Base + static_cast<SIZE_T>(s.Pitch) * static_cast<UINT>(rows(ty.A));
    const BYTE *l1 = s.Base + static_cast<SIZE_T>(s.Pitch) * static_cast<UINT>(rows(ty.B));
    Pixel r;
    r.C[0] = Mix(Mix(LoadSample(l0, x0, wide), LoadSample(l0, x1, wide), tx.F),
                 Mix(LoadSample(l1, x0, wide), LoadSample(l1, x1, wide), tx.F), ty.F);
    /* 4:2:0 with the chroma sample at the left luma sample, between two rows */
    const RowMap crows = MakeRowMap((s.Height + 1) / 2, field);
    const Tap cx = MakeTap((x - 0.5f) * 0.5f);
    const Tap cy = MakeTap((ry + 0.5f) * 0.5f - 0.5f);
    const int cw = (s.Width + 1) / 2;
    const int u0 = ClampInt(cx.A, 0, cw - 1) * 2, u1 = ClampInt(cx.B, 0, cw - 1) * 2;
    const BYTE *c0 = s.Chroma + static_cast<SIZE_T>(s.Pitch) * static_cast<UINT>(crows(cy.A));
    const BYTE *c1 = s.Chroma + static_cast<SIZE_T>(s.Pitch) * static_cast<UINT>(crows(cy.B));
    for (int i = 0; i < 2; ++i) {
        r.C[1 + i] = Mix(Mix(LoadSample(c0, u0 + i, wide), LoadSample(c0, u1 + i, wide), cx.F),
                         Mix(LoadSample(c1, u0 + i, wide), LoadSample(c1, u1 + i, wide), cx.F), cy.F);
    }
    r.C[3] = 1.0f;
    return r;
}

/* ---------- Rows ---------- */

/* Colours of a row, one array each: Y U V or R G B, then alpha. */
struct Row { float *C[4]; };

static inline UINT32 ToCode(float v, float top) { return static_cast<UINT32>(Clamp01(v) * top + 0.5f); }

static void StoreRow(const Surface &s, int x, int y, int n, const Row &row, bool keepAlpha)
{
    BYTE *at = s.Base + static_cast<SIZE_T>(s.Pitch) * static_cast<UINT>(y) + static_cast<UINT>(x) * 4u;
    const bool ten = s.Format == DXGI_FORMAT_R10G10B10A2_UNORM, rgba = s.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
    const UINT32 rs = ten || rgba ? 0u : 16u, gs = ten ? 10u : 8u, bs = ten ? 20u : rgba ? 16u : 0u, as = ten ? 30u : 24u;
    const float top = ten ? 1023.0f : 255.0f, alphaTop = ten ? 3.0f : 255.0f;
    const UINT32 keep = keepAlpha ? (ten ? 0xC0000000u : 0xFF000000u) : 0u;
    const float *__restrict r = row.C[0], *__restrict g = row.C[1], *__restrict b = row.C[2], *__restrict a = row.C[3];
    auto *__restrict out = reinterpret_cast<UINT32 *>(at); /* pitch and pixels are multiples of 4 */
    for (int i = 0; i < n; ++i) {
        const UINT32 p = (ToCode(r[i], top) << rs) | (ToCode(g[i], top) << gs) | (ToCode(b[i], top) << bs) | (ToCode(a[i], alphaTop) << as);
        out[i] = (p & ~keep) | (out[i] & keep);
    }
}

static void StoreSamples(BYTE *at, bool wide, int n, const float *__restrict v)
{
    if (!wide) {
        for (int i = 0; i < n; ++i) at[i] = static_cast<BYTE>(ToCode(v[i], 255.0f));
        return;
    }
    auto *__restrict out = reinterpret_cast<UINT16 *>(at);
    for (int i = 0; i < n; ++i) out[i] = static_cast<UINT16>(ToCode(v[i], 1023.0f) << 6);
}

/* n samples from the rows a and b, mixed; step 2: every second one (U or V) */
static void LoadMixed(const BYTE *a, const BYTE *b, float f, bool wide, int step, int n, float *__restrict out)
{
    if (wide) {
        const auto *pa = reinterpret_cast<const UINT16 *>(a), *pb = reinterpret_cast<const UINT16 *>(b);
        const float kb = f / 1023.0f, ka = 1.0f / 1023.0f - kb;
        for (int i = 0; i < n; ++i) out[i] = static_cast<float>(pa[i * step] >> 6) * ka + static_cast<float>(pb[i * step] >> 6) * kb;
        return;
    }
    const float kb = f / 255.0f, ka = 1.0f / 255.0f - kb;
    if (step == 1) {
        for (int i = 0; i < n; ++i) out[i] = static_cast<float>(a[i]) * ka + static_cast<float>(b[i]) * kb;
    } else {
        for (int i = 0; i < n; ++i) out[i] = static_cast<float>(a[i * 2]) * ka + static_cast<float>(b[i * 2]) * kb;
    }
}

static void LoadMixedPacked(const Surface &s, int ya, int yb, float f, float *const out[4])
{
    const auto *a = reinterpret_cast<const UINT32 *>(s.Base + static_cast<SIZE_T>(s.Pitch) * static_cast<UINT>(ya));
    const auto *b = reinterpret_cast<const UINT32 *>(s.Base + static_cast<SIZE_T>(s.Pitch) * static_cast<UINT>(yb));
    const bool ten = s.Format == DXGI_FORMAT_R10G10B10A2_UNORM, rgba = s.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
    const UINT32 shift[4] = { ten || rgba ? 0u : 16u, ten ? 10u : 8u, ten ? 20u : rgba ? 16u : 0u, ten ? 30u : 24u };
    for (int c = 0; c < 4; ++c) {
        const UINT32 mask = !ten ? 0xFFu : c == 3 ? 3u : 0x3FFu, sh = shift[c];
        const float kb = f / static_cast<float>(mask), ka = 1.0f / static_cast<float>(mask) - kb;
        float *__restrict o = out[c];
        for (int i = 0; i < s.Width; ++i) {
            o[i] = static_cast<float>((a[i] >> sh) & mask) * ka + static_cast<float>((b[i] >> sh) & mask) * kb;
        }
    }
    if (s.Format == DXGI_FORMAT_B8G8R8X8_UNORM) {
        for (int i = 0; i < s.Width; ++i) out[3][i] = 1.0f;
    }
}

/* ---------- Streams ---------- */

struct StreamState {
    Surface      Src;
    ColourMatrix Colour;
    RECT         Dst;
    /* source position of an output position: X = Xx * x + Xy * y + X0, Y = Yx * x + Yy * y + Y0 */
    float        Xx, Xy, X0, Yx, Yy, Y0;
    UINT         Field;
    bool         Blend;
    float        Alpha;
    /* not turned by 90 or 270 degrees: the columns of an output row are the same in all of them */
    Tap         *Columns;       /* one for each output column of Dst */
    Tap         *ChromaColumns;
    float       *Mixed[4];      /* a source row, between two rows of the picture */
};

static bool OpenStream(const GpuUmdVideoProcessStream &p, const ColourInfo &outCs, bool out10, int left, int right, StreamState *st)
{
    *st = {};
    if (!OpenSurface(p.Res, p.Subres, &st->Src)) return false;
    const float sw = static_cast<float>(p.Src.right - p.Src.left), sh = static_cast<float>(p.Src.bottom - p.Src.top);
    const float dw = static_cast<float>(p.Dst.right - p.Dst.left), dh = static_cast<float>(p.Dst.bottom - p.Dst.top);
    if (sw <= 0.0f || sh <= 0.0f || dw <= 0.0f || dh <= 0.0f) return false;

    ColourInfo in = DescribeColourSpace(p.ColourSpace);
    const bool planar = IsPlanar(st->Src.Format);
    if (!in.Known || in.Yuv != planar) {
        in = DescribeColourSpace(planar ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }
    const bool in10 = st->Src.Format == DXGI_FORMAT_P010 || st->Src.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
    st->Colour = MakeColourMatrix(in, in10, outCs, out10);
    st->Dst = p.Dst;
    if (st->Dst.left < left) st->Dst.left = left;
    if (st->Dst.right > right) st->Dst.right = right;
    if (st->Dst.left >= st->Dst.right) return false;
    st->Field = p.Field;
    st->Blend = p.AlphaEnable;
    st->Alpha = Clamp01(p.Alpha);

    /* The source rectangle is in the input surface as it lies (the runtime checks it against that, whatever
     * the documentation says). What it cuts out is turned clockwise, then flipped, then scaled to the
     * destination rectangle. (u, v): position in the turned and flipped cut-out. */
    const UINT turns = (p.Orientation >> 1) & 3u;
    const bool flip = (p.Orientation & 1u) != 0u;
    const float ow = (turns & 1u) ? sh : sw, oh = (turns & 1u) ? sw : sh;
    const float us = (flip ? -ow : ow) / dw, vs = oh / dh;
    const float u0 = (flip ? ow : 0.0f) - us * static_cast<float>(p.Dst.left), v0 = -vs * static_cast<float>(p.Dst.top);
    const float l = static_cast<float>(p.Src.left), t = static_cast<float>(p.Src.top);
    switch (turns) {
    case 0u: st->Xx = us;  st->X0 = l + u0;      st->Yy = vs;  st->Y0 = t + v0;      break;
    case 1u: st->Xy = vs;  st->X0 = l + v0;      st->Yx = -us; st->Y0 = t + sh - u0; break;
    case 2u: st->Xx = -us; st->X0 = l + sw - u0; st->Yy = -vs; st->Y0 = t + sh - v0; break;
    default: st->Xy = -vs; st->X0 = l + sw - v0; st->Yx = us;  st->Y0 = t + u0;      break;
    }
    if (turns & 1u) return true;

    const SIZE_T n = static_cast<SIZE_T>(st->Dst.right - st->Dst.left);
    st->Columns = static_cast<Tap *>(malloc(sizeof(Tap) * n * 2u));
    st->Mixed[0] = static_cast<float *>(malloc(sizeof(float) * static_cast<SIZE_T>(st->Src.Width) * 4u));
    if (!st->Columns || !st->Mixed[0]) return false;
    st->ChromaColumns = st->Columns + n;
    for (int c = 1; c < 4; ++c) st->Mixed[c] = st->Mixed[0] + static_cast<SIZE_T>(st->Src.Width) * static_cast<UINT>(c);
    const auto column = [](float pos, int count) {
        Tap a = MakeTap(pos);
        a.A = ClampInt(a.A, 0, count - 1);
        a.B = ClampInt(a.B, 0, count - 1);
        return a;
    };
    for (SIZE_T i = 0u; i < n; ++i) {
        const float x = st->Xx * (static_cast<float>(st->Dst.left) + static_cast<float>(i) + 0.5f) + st->X0 - 0.5f;
        st->Columns[i] = column(x, st->Src.Width);
        st->ChromaColumns[i] = column(x * 0.5f, (st->Src.Width + 1) / 2);
    }
    return true;
}

static void CloseStream(StreamState *st)
{
    free(st->Columns);
    free(st->Mixed[0]);
}

static void MixColumns(const Tap *__restrict t, const float *__restrict in, int n, float *__restrict out)
{
    for (int i = 0; i < n; ++i) out[i] = Mix(in[t[i].A], in[t[i].B], t[i].F);
}

/* The samples of the output row y, from Dst.left to Dst.right. */
static void SampleRow(const StreamState &st, int y, const Row &out)
{
    const Surface &s = st.Src;
    const int n = static_cast<int>(st.Dst.right - st.Dst.left);
    const float fy = static_cast<float>(y) + 0.5f;
    if (!st.Columns) {
        for (int i = 0; i < n; ++i) {
            const float fx = static_cast<float>(st.Dst.left + i) + 0.5f;
            const Pixel p = SampleSurface(s, st.Xx * fx + st.Xy * fy + st.X0, st.Yx * fx + st.Yy * fy + st.Y0, st.Field);
            for (int c = 0; c < 4; ++c) out.C[c][i] = p.C[c];
        }
        return;
    }
    const RowMap rows = MakeRowMap(s.Height, st.Field);
    const float sy = st.Yy * fy + st.Y0 - 0.5f;
    const float ry = rows.Step == 1 ? sy : (sy - static_cast<float>(rows.First)) * 0.5f;
    const Tap ty = MakeTap(ry);
    if (!IsPlanar(s.Format)) {
        LoadMixedPacked(s, rows(ty.A), rows(ty.B), ty.F, st.Mixed);
        for (int c = 0; c < 4; ++c) MixColumns(st.Columns, st.Mixed[c], n, out.C[c]);
        return;
    }
    const bool wide = s.Format == DXGI_FORMAT_P010;
    const RowMap crows = MakeRowMap((s.Height + 1) / 2, st.Field);
    const Tap cy = MakeTap((ry + 0.5f) * 0.5f - 0.5f);
    const auto at = [&s](const BYTE *base, int r) { return base + static_cast<SIZE_T>(s.Pitch) * static_cast<UINT>(r); };
    const BYTE *c0 = at(s.Chroma, crows(cy.A)), *c1 = at(s.Chroma, crows(cy.B));
    const int second = wide ? 2 : 1;
    LoadMixed(at(s.Base, rows(ty.A)), at(s.Base, rows(ty.B)), ty.F, wide, 1, s.Width, st.Mixed[0]);
    LoadMixed(c0, c1, cy.F, wide, 2, (s.Width + 1) / 2, st.Mixed[1]);
    LoadMixed(c0 + second, c1 + second, cy.F, wide, 2, (s.Width + 1) / 2, st.Mixed[2]);
    MixColumns(st.Columns, st.Mixed[0], n, out.C[0]);
    MixColumns(st.ChromaColumns, st.Mixed[1], n, out.C[1]);
    MixColumns(st.ChromaColumns, st.Mixed[2], n, out.C[2]);
    for (int i = 0; i < n; ++i) out.C[3][i] = 1.0f;
}

/* Converts the samples and puts them over the row. */
static void ComposeRow(const StreamState &st, const Row &in, const Row &row, int offset, int n)
{
    const float *__restrict a = in.C[0], *__restrict b = in.C[1], *__restrict c = in.C[2], *__restrict alpha = in.C[3];
    for (int k = 0; k < 3; ++k) {
        const float *m = st.Colour.M[k];
        const float m0 = m[0], m1 = m[1], m2 = m[2], off = st.Colour.Off[k], planarAlpha = st.Alpha;
        float *__restrict d = row.C[k] + offset;
        if (st.Blend) {
            for (int i = 0; i < n; ++i) d[i] = Mix(d[i], Clamp01(m0 * a[i] + m1 * b[i] + m2 * c[i] + off), alpha[i] * planarAlpha);
        } else {
            for (int i = 0; i < n; ++i) d[i] = Clamp01(m0 * a[i] + m1 * b[i] + m2 * c[i] + off);
        }
    }
}

void ExecuteVideoProcessOp(GpuUmdDevice *dev, const GpuUmdRecordedOp &op)
{
    const GpuUmdVideoProcessPayload *p = op.VideoProcPayload;
    if (!dev || !p) return;
    const auto sync = [dev](GpuUmdResource *r, bool written) {
        if (!dev->PvrCtx || !r || !r->CpuBase) return;
        EnterCriticalSection(&dev->ExecLock);
        dev->PvrBridge.SyncCpu(dev->PvrCtx, r->CpuBase, written ? 1u : 0u);
        LeaveCriticalSection(&dev->ExecLock);
    };

    Surface out;
    if (!OpenSurface(p->Out, p->OutSubres, &out)) {
        TraceFmt(L"sunxi_gpu_d3d12: ProcessFrames: output format %u not usable",
                 p->Out ? static_cast<UINT>(p->Out->Format) : 0u);
        return;
    }
    const bool planar = IsPlanar(out.Format), wide = out.Format == DXGI_FORMAT_P010;
    const bool out10 = wide || out.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
    ColourInfo outCs = DescribeColourSpace(p->OutColourSpace);
    if (!outCs.Known || outCs.Yuv != planar) {
        outCs = DescribeColourSpace(planar ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }
    /* A chroma sample belongs to two columns and two rows. */
    const int even = planar ? ~1 : ~0;
    const int left = ClampInt(p->Target.left, 0, out.Width) & even, right = ClampInt(p->Target.right, 0, out.Width);
    const int top = ClampInt(p->Target.top, 0, out.Height) & even, bottom = ClampInt(p->Target.bottom, 0, out.Height);
    if (left >= right || top >= bottom) return;

    const int width = right - left, chromaWidth = (width + 1) / 2;
    /* the row, the samples of a stream, the chroma of two rows (U V U V ...) */
    auto *memory = static_cast<float *>(malloc(sizeof(float) * (static_cast<SIZE_T>(width) * 8u + static_cast<SIZE_T>(chromaWidth) * 2u)));
    if (!memory) return;
    Row row, samples;
    for (int c = 0; c < 4; ++c) {
        row.C[c] = memory + static_cast<SIZE_T>(width) * static_cast<UINT>(c);
        samples.C[c] = memory + static_cast<SIZE_T>(width) * static_cast<UINT>(4 + c);
    }
    float *chroma = memory + static_cast<SIZE_T>(width) * 8u;

    StreamState streams[SUNXI_D12_VPROC_MAX_STREAMS];
    bool open[SUNXI_D12_VPROC_MAX_STREAMS] = {};
    for (UINT i = 0u; i < p->NumStreams; ++i) {
        sync(p->Streams[i].Res, false);
        open[i] = OpenStream(p->Streams[i], outCs, out10, left, right, &streams[i]);
    }
    sync(p->Out, false); /* the part outside of the target rectangle stays */

    float background[4];
    memcpy(background, p->Background, sizeof(background));
    const bool fromStream = p->AlphaFill == D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_SOURCE_STREAM;
    if (p->AlphaFill != D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_BACKGROUND) background[3] = 1.0f;
    const bool keepAlpha = p->AlphaFill == D3D12DDI_VIDEO_PROCESS_ALPHA_FILL_MODE_0020_DESTINATION;

    for (int y = top; y < bottom; ++y) {
        for (int c = 0; c < 4; ++c) {
            for (int x = 0; x < width; ++x) row.C[c][x] = background[c];
        }
        for (UINT i = 0u; i < p->NumStreams; ++i) {
            const StreamState &s = streams[i];
            if (!open[i] || y < s.Dst.top || y >= s.Dst.bottom) continue;
            const int offset = s.Dst.left - left, n = static_cast<int>(s.Dst.right - s.Dst.left);
            SampleRow(s, y, samples);
            ComposeRow(s, samples, row, offset, n);
            if (fromStream && i == p->AlphaFillStream) memcpy(row.C[3] + offset, samples.C[3], sizeof(float) * static_cast<SIZE_T>(n));
        }
        if (!planar) {
            StoreRow(out, left, y, width, row, keepAlpha);
            continue;
        }
        const SIZE_T sample = wide ? 2u : 1u;
        StoreSamples(out.Base + static_cast<SIZE_T>(out.Pitch) * static_cast<UINT>(y) + static_cast<UINT>(left) * sample, wide, width, row.C[0]);
        const bool second = ((y - top) & 1) != 0;
        const float weight = second || y + 1 < bottom ? 0.25f : 0.5f; /* the last row alone counts twice, like the last column */
        for (int x = 0; x < chromaWidth; ++x) {
            const int x0 = x * 2, x1 = x0 + 1 < width ? x0 + 1 : x0;
            const float u = (row.C[1][x0] + row.C[1][x1]) * weight, v = (row.C[2][x0] + row.C[2][x1]) * weight;
            chroma[x0] = second ? chroma[x0] + u : u;
            chroma[x0 + 1] = second ? chroma[x0 + 1] + v : v;
        }
        if (second || y + 1 == bottom) {
            StoreSamples(out.Chroma + static_cast<SIZE_T>(out.Pitch) * static_cast<UINT>(y / 2) + static_cast<UINT>(left) * sample, wide,
                         chromaWidth * 2, chroma);
        }
    }
    for (UINT i = 0u; i < p->NumStreams; ++i) CloseStream(&streams[i]);
    free(memory);
    sync(p->Out, true);
}

/* ---------- Recording ---------- */

static UINT FieldToShow(D3D12DDI_VIDEO_FIELD_TYPE_0020 type, UINT outputIndex)
{
    if (type == D3D12DDI_VIDEO_FIELD_TYPE_0020_NONE) return 0u;
    const bool topFirst = type == D3D12DDI_VIDEO_FIELD_TYPE_0020_INTERLACED_TOP_FIELD_FIRST;
    return ((outputIndex & 1u) == 0u) == topFirst ? 1u : 2u;
}

template <typename InputT>
static void RecordProcessFrames(D3D12DDI_HCOMMANDLIST hCl, D3D12DDI_HVIDEOPROCESSOR_0020 hVp,
                                const D3D12DDIARG_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS_0032 *pOut,
                                const InputT *pIn, UINT numStreams, const D3D12DDI_VIDEO_FIELD_TYPE_0020 *fields)
{
    auto *cl = static_cast<GpuUmdCommandList *>(hCl.pDrvPrivate);
    auto *vp = static_cast<GpuUmdVideoProcessor *>(hVp.pDrvPrivate);
    if (!cl || !vp || !pOut || (numStreams && !pIn)) return;
    vp->ProcessCount++;
    auto *payload = static_cast<GpuUmdVideoProcessPayload *>(calloc(1, sizeof(GpuUmdVideoProcessPayload)));
    if (!payload) return;
    auto *op = AllocRecordedOp(cl);
    if (!op) {
        free(payload);
        return;
    }
    const auto rect = [](const D3D12DDI_RECT &r) { return RECT{ r.left, r.top, r.right, r.bottom }; };
    payload->Out = static_cast<GpuUmdResource *>(pOut->OutputStream[0].hDrvTexture2D.pDrvPrivate);
    payload->OutSubres = pOut->OutputStream[0].Subresource;
    payload->Target = rect(pOut->TargetRectangle);
    payload->OutColourSpace = vp->OutputColorSpace;
    payload->AlphaFill = vp->AlphaFill;
    payload->AlphaFillStream = vp->AlphaFillStream;
    memcpy(payload->Background, vp->Background, sizeof(payload->Background));
    payload->NumStreams = numStreams < SUNXI_D12_VPROC_MAX_STREAMS ? numStreams : SUNXI_D12_VPROC_MAX_STREAMS;
    for (UINT i = 0u; i < payload->NumStreams; ++i) {
        GpuUmdVideoProcessStream &s = payload->Streams[i];
        s.Res = static_cast<GpuUmdResource *>(pIn[i].InputStream[0].hDrvInputTexture.pDrvPrivate);
        s.Subres = pIn[i].InputStream[0].Subresource;
        s.Src = rect(pIn[i].Transform.SourceRectangle);
        s.Dst = rect(pIn[i].Transform.DestinationRectangle);
        s.Orientation = static_cast<UINT>(pIn[i].Transform.Orientation);
        s.AlphaEnable = pIn[i].AlphaBlending.Enable != FALSE;
        s.Alpha = pIn[i].AlphaBlending.Alpha;
        s.ColourSpace = vp->InputColorSpace[i];
        s.Field = FieldToShow(fields[i], pIn[i].RateInfo.OutputIndex);
    }
    op->Kind = GpuUmdRecordedOp::OpVideoProcess;
    op->Dst = payload->Out;
    op->VideoProcPayload = payload;
}

VOID APIENTRY ClVideoProcessFrame(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HVIDEOPROCESSOR_0020 hVp,
    const D3D12DDIARG_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS_0032 *pOut,
    const D3D12DDIARG_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS_0032 *pIn,
    UINT numStreams)
{
    const auto *vp = static_cast<const GpuUmdVideoProcessor *>(hVp.pDrvPrivate);
    if (vp) RecordProcessFrames(hCl, hVp, pOut, pIn, numStreams, vp->FieldType);
}

VOID APIENTRY ClVideoProcessFrame0043(
    D3D12DDI_HCOMMANDLIST hCl,
    D3D12DDI_HVIDEOPROCESSOR_0020 hVp,
    const D3D12DDIARG_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS_0032 *pOut,
    const D3D12DDIARG_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS_0043 *pIn,
    UINT numStreams)
{
    D3D12DDI_VIDEO_FIELD_TYPE_0020 fields[SUNXI_D12_VPROC_MAX_STREAMS] = {};
    for (UINT i = 0u; pIn && i < numStreams && i < SUNXI_D12_VPROC_MAX_STREAMS; ++i) fields[i] = pIn[i].FieldType;
    RecordProcessFrames(hCl, hVp, pOut, pIn, numStreams, fields);
}

/* ---------- Processor objects ---------- */

static D3D12DDI_VIDEO_FIELD_TYPE_0020 FieldTypeOf(const D3D12DDI_VIDEO_PROCESSOR_INPUT_STREAM_DESC_0032 &d) { return d.FieldType; }
static D3D12DDI_VIDEO_FIELD_TYPE_0020 FieldTypeOf(const D3D12DDI_VIDEO_PROCESSOR_INPUT_STREAM_DESC_0043 &)
{
    return D3D12DDI_VIDEO_FIELD_TYPE_0020_NONE; /* given with each frame */
}

template <typename ArgsT>
static HRESULT InitVideoProcessor(const ArgsT *pArgs, D3D12DDI_HVIDEOPROCESSOR_0020 hVp)
{
    auto *vp = static_cast<GpuUmdVideoProcessor *>(hVp.pDrvPrivate);
    if (!vp || !pArgs) return E_INVALIDARG;
    memset(vp, 0, sizeof(*vp));
    vp->NodeMask = pArgs->NodeMask ? pArgs->NodeMask : 1u;
    vp->OutputFormat = pArgs->OutputStream.Format;
    vp->OutputColorSpace = pArgs->OutputStream.ColorSpace;
    vp->AlphaFill = pArgs->OutputStream.AlphaFillMode;
    vp->AlphaFillStream = pArgs->OutputStream.AlphaFillModeSourceStreamIndex;
    memcpy(vp->Background, pArgs->OutputStream.BackgroundColor, sizeof(vp->Background));
    for (UINT i = 0u; i < pArgs->NumInputStreams && i < SUNXI_D12_VPROC_MAX_STREAMS && pArgs->pInputStreams; ++i) {
        vp->InputColorSpace[i] = pArgs->pInputStreams[i].ColorSpace;
        vp->FieldType[i] = FieldTypeOf(pArgs->pInputStreams[i]);
    }
    return S_OK;
}

SIZE_T APIENTRY DdiCalcVideoProcessorSize(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0032 *) { return sizeof(GpuUmdVideoProcessor); }
SIZE_T APIENTRY DdiCalcVideoProcessorSize0043(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0043 *) { return sizeof(GpuUmdVideoProcessor); }
SIZE_T APIENTRY DdiCalcVideoProcessorSize0072(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0072 *) { return sizeof(GpuUmdVideoProcessor); }
HRESULT APIENTRY DdiCreateVideoProcessor(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0032 *pArgs, D3D12DDI_HVIDEOPROCESSOR_0020 hVp)
{
    return InitVideoProcessor(pArgs, hVp);
}
HRESULT APIENTRY DdiCreateVideoProcessor0043(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0043 *pArgs, D3D12DDI_HVIDEOPROCESSOR_0020 hVp)
{
    return InitVideoProcessor(pArgs, hVp);
}
HRESULT APIENTRY DdiCreateVideoProcessor0072(D3D12DDI_HDEVICE, CONST D3D12DDIARG_CREATE_VIDEO_PROCESSOR_0072 *pArgs, D3D12DDI_HVIDEOPROCESSOR_0020 hVp)
{
    return InitVideoProcessor(pArgs, hVp);
}
VOID APIENTRY DdiDestroyVideoProcessor(D3D12DDI_HDEVICE, D3D12DDI_HVIDEOPROCESSOR_0020) {}

} // namespace sunxi_d3d12
