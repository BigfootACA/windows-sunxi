/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../sunxi_npu_compact.h"
#include "../vip_v83.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

_Static_assert(sizeof(SUNXI_NPU_COMPACT) == 72, "unexpected compact prefix");
_Static_assert(offsetof(SUNXI_COMPACT_PACKET, Data) == 72, "wire offset");
_Static_assert(sizeof(SUNXI_NPU_ESCAPE_WIDE) == 4448, "wide ABI changed");

static SUNXI_NPU_ESCAPE_BATCH app, work, snapshot;
static SUNXI_COMPACT_PACKET packet, original;
static const uint64_t tag = UINT64_C(0x1234567800000099);
static unsigned trials;

static void Prepare(unsigned w, unsigned h, unsigned depth, unsigned count)
{
    memset(&app, 0xcc, sizeof(app));
    app.Count = count;
    SUNXI_QCONV_WIDE *op = &app.First.Conv;
    op->Width = w;
    op->Height = h;
    op->InputZero = 125;
    op->FilterZero = 128;
    op->OutputZero = 100;
    op->ExtraChannels = (uint8_t)(depth-1);
    op->BiasBits = (uint32_t)-17;
    op->ScaleBits = 0x3e800000;
    for (unsigned k = 0; k < 9*depth; ++k) op->Filter[k] = (uint8_t)k;
    for (unsigned t = 0; t < count; ++t) {
        uint8_t *input = t ? app.Extra[t-1].Input : op->Input;
        for (unsigned k = 0; k < w*h*depth; ++k) input[k] = (uint8_t)(k + 19*t);
    }
}

static void RoundTrip(unsigned w, unsigned h, unsigned depth, unsigned count)
{
    Prepare(w, h, depth, count);
    SUNXI_NPU_COMPACT *p = &packet.Prefix;
    const SUNXI_QCONV_WIDE *op = &app.First.Conv;
    SUNXI_NPU_ESCAPE_BATCH *group = count == 1 ? NULL : &app;
    const unsigned weights = depth*9;
    const unsigned input = depth*w*h;
    const unsigned output = (w-2)*(h-2);
    const unsigned used = weights + input*count;
    const unsigned size = 72u + ((used + 3u) & ~3u);
    assert(!SunxiCompactEncode(p, size-1, op, group, tag));
    assert(!SunxiCompactEncode(p, size, op, group, 0));
    memset(&packet, 0x77, sizeof(packet));
    assert(SunxiCompactEncode(p, size, op, group, tag) == size);
    assert(size < (count == 1 ? sizeof(app.First) : SunxiBatchPacketBytes(count)));
    for (unsigned i = used; i < size-72; ++i) assert(!packet.Data[i]);
    if (size < sizeof(packet)) assert(packet.Data[size-72] == 0x77);
    // Allocate exactly what KMT captures, with sanitizer redzones.
    SUNXI_NPU_COMPACT *wire = malloc(size);
    assert(wire);
    memcpy(wire, p, size);
    memset(&work, 0x34, sizeof(work));
    assert(SunxiCompactDecode(wire, size, &work));
    assert(work.Count == count && !work.First.BytesWritten && !work.First.Sequence);
    assert(!memcmp(&work.First.Conv, op, offsetof(SUNXI_QCONV_WIDE, Filter) + weights));
    for (unsigned t = 0; t < count; ++t) {
        const uint8_t *src = t ? app.Extra[t-1].Input : op->Input;
        const uint8_t *captured = t ? work.Extra[t-1].Input : work.First.Conv.Input;
        assert(!memcmp(src, captured, input));
        if (input < SUNXI_QCONV_MAX_INPUT) assert(captured[input] == 0x34);
        uint8_t *dst = t ? work.Extra[t-1].Output : work.First.Output;
        for (unsigned k = 0; k < output; ++k) dst[k] = (uint8_t)(k + t*7);
    }
    work.First.EventId = 29;
    work.First.IrqStatus = 1u << 29;
    work.First.BytesWritten = output * count;
    assert(!SunxiCompactComplete(wire, size, &work)); // no completion yet
    assert(!memcmp(wire, p, size));
    work.First.Sequence = 51;
    assert(SunxiCompactComplete(wire, size, &work));
    snapshot = app;
    uint8_t *single = app.First.Output;
    assert(!SunxiCompactReceive(wire, size, op, group, single, output, tag - 1));
    assert(!SunxiCompactReceive(wire, size-1, op, group, single, output, tag));
    if (!group) assert(!SunxiCompactReceive(wire, size, op, NULL, single, output-1, tag));
    assert(!memcmp(&snapshot, &app, sizeof(app)));
    assert(SunxiCompactReceive(wire, size, op, group, single, output, tag));
    if (group) assert(app.First.Sequence == 51 && app.First.BytesWritten == count * output);
    for (unsigned t = 0; t < count; ++t) {
        const uint8_t *dst = t ? app.Extra[t-1].Output : app.First.Output;
        for (unsigned k = 0; k < output; ++k) assert(dst[k] == (uint8_t)(k + t*7));
        if (output < SUNXI_QCONV_MAX_OUTPUT) assert(dst[output] == 0xcc);
    }
    free(wire);
    ++trials;
}

static void Fixed(unsigned count)
{
    Prepare(8, 8, 1, count);
    SUNXI_NPU_ESCAPE_HEADER *h = &app.First.Header;
    const uint32_t bytes = count == 1 ? (uint32_t)sizeof(app.First) : SunxiBatchPacketBytes(count);
    h->Magic = SUNXI_NPU_ESCAPE_MAGIC;
    h->Version = SUNXI_NPU_UAPI_VERSION;
    h->Op = count == 1 ? SunxiNpuEscWide : SunxiNpuEscTileBatch;
    h->Reserved = 0;
    h->PayloadBytes = bytes - (uint32_t)sizeof(*h);
    assert(!SunxiFixedCapture(h, bytes - 1, &work));
    assert(!SunxiFixedCapture(h, bytes + 1, &work));
    assert(SunxiFixedCapture(h, bytes, &work));
    assert(work.Count == count);
    assert(!app.First.Sequence && !app.First.BytesWritten);
    snapshot = app;
    memset(work.First.Output, 17, 36);
    for (unsigned i = 1; i < count; ++i) memset(work.Extra[i-1].Output, (int)(17+i), 36);
    // A failed pass must never make the first result visible to the caller.
    assert(!SunxiFixedPublish(h, bytes, &work));
    assert(!memcmp(&app, &snapshot, sizeof(app)));
    work.First.EventId = 0;
    work.First.IrqStatus = 1;
    work.First.Sequence = 123;
    work.First.BytesWritten = 36 * count - 1;
    assert(!SunxiFixedPublish(h, bytes, &work));
    assert(!memcmp(&app, &snapshot, sizeof(app)));
    work.First.BytesWritten++;
    assert(SunxiFixedPublish(h, bytes, &work));
    assert(app.First.BytesWritten == 36*count && app.First.Sequence == 123);
    for (unsigned i = 0; i < count; ++i) {
        uint8_t *v = i ? app.Extra[i-1].Output : app.First.Output;
        assert(v[0] == 17+i && v[35] == 17+i && v[36] == 0xcc);
    }
    if (count > 1) {
        app.Count = 0xffffffffu;
        assert(!SunxiFixedCapture(h, bytes, &work));
    }
}

static void Malformed(void)
{
    Prepare(5, 5, 1, 8);
    SUNXI_NPU_COMPACT *p = &packet.Prefix;
    const SUNXI_QCONV_WIDE *op = &app.First.Conv;
    uint32_t size = SunxiCompactEncode(p, sizeof(packet), op, &app, tag);
    assert(size == 284);
    original = packet;
    snapshot = work;
    for (uint32_t i = 0; i < size; ++i) assert(!SunxiCompactDecode(p, i, &work));
    assert(!SunxiCompactDecode(p, UINT32_MAX, &work));
    assert(!SunxiCompactDecode(p, size + 1, &work));
#define BAD_REQUEST(field, value) do { \
    p->field = (value); \
    assert(!SunxiCompactDecode(p, size, &work)); \
    packet = original; \
} while (0)
    BAD_REQUEST(Header.Magic, 0);
    BAD_REQUEST(Header.Reserved, 1);
    BAD_REQUEST(Header.PayloadBytes, 0);
    BAD_REQUEST(Header.Op, SunxiNpuEscWide);
    BAD_REQUEST(Header.Version, 0);
    BAD_REQUEST(Count, 0);
    BAD_REQUEST(Count, 9);
    BAD_REQUEST(Count, UINT32_MAX);
    BAD_REQUEST(Width, UINT32_MAX);
    BAD_REQUEST(Height, 2);
    BAD_REQUEST(ExtraChannels, 255);
    BAD_REQUEST(ScaleBits, 0x7fc00000);
    BAD_REQUEST(BiasBits, 0x7fffffff);
    BAD_REQUEST(FilterZero, 127);
    BAD_REQUEST(RequestId, 0);
    BAD_REQUEST(Sequence, 51);
    BAD_REQUEST(EventId, 1);
    BAD_REQUEST(IrqStatus, 1);
    BAD_REQUEST(BytesWritten, 72);
#undef BAD_REQUEST
    packet.Data[209] = 1;
    assert(!SunxiCompactDecode(p, size, &work));
    assert(!memcmp(&snapshot, &work, sizeof(work)));
    packet = original;
    assert(SunxiCompactDecode(p, size, &work));
    work.First.Sequence = 12;
    work.First.BytesWritten = 72;
    work.First.EventId = 0;
    work.First.IrqStatus = 1;
    assert(SunxiCompactComplete(p, size, &work));
    original = packet;
    snapshot = app;
#define BAD_RESPONSE(field, value) do { \
    p->field = (value); \
    assert(!SunxiCompactReceive(p, size, op, &app, NULL, 0, tag)); \
    assert(!memcmp(&snapshot, &app, sizeof(app))); \
    packet = original; \
} while (0)
    BAD_RESPONSE(Header.Status, 1);
    BAD_RESPONSE(Count, 2);
    BAD_RESPONSE(Sequence, 0);
    BAD_RESPONSE(RequestId, tag+1);
    BAD_RESPONSE(InputZero, 0);
    BAD_RESPONSE(ScaleBits, 0x3f800000);
    BAD_RESPONSE(BytesWritten, 71);
    BAD_RESPONSE(EventId, 30);
    BAD_RESPONSE(IrqStatus, 0x80000001u);
#undef BAD_RESPONSE
}

int main(void)
{
    for (unsigned d = 1; d <= 160; ++d) {
        for (unsigned count = 1; count <= 8; ++count) {
            RoundTrip(3,3,d,count);
            if (d * 4 * 3 <= 2048) RoundTrip(4,3,d,count);
        }
    }
    for (unsigned count = 1; count <= 8; ++count) {
        RoundTrip(32,16,4,count);
        RoundTrip(16,16,8,count);
        if (count <= 4) RoundTrip(32,32,2,count);
    }
    for (unsigned n = 1; n <= 8; ++n) Fixed(n);
    puts("PASS fixed request capture and atomic publication for 1..8 tiles");
    Malformed();
    printf("PASS %u compact round trips, truncation, padding, stale replies, no partial output\n", trials);
    return 0;
}
