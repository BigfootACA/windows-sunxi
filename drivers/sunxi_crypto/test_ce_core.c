/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ce_core.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const CE_CAPABILITIES Enabled = {
    CE_OP_MASK(CeEncryptAes128Cbc) | CE_OP_MASK(CeSha256), 4, 1024
};
static const CE_MAPPING Mappings[] = {
    {{2, 1}, 1, 256,   0, 128, CeRead},
    {{2, 2}, 2, 256,   0, 128, CeWrite},
    {{2, 3}, 3,  32,   0,  32, CeRead},
    {{2, 4}, 1, 256,  16, 128, CeWrite},
    {{2, 5}, 1, 256, 128, 128, CeWrite},
};
static const CE_AUTHORIZED_KEY Key = {{2, 7}, CE_OP_MASK(CeEncryptAes128Cbc), 16};
static const CE_REQUEST Aes = {
    .Operation = CeEncryptAes128Cbc,
    .Key = {2, 7},
    .Iv = {{2, 3}, 0, 16},
    .InputCount = 2, .OutputCount = 1,
    .Input = {{{2, 1}, 0, 16}, {{2, 1}, 16, 16}},
    .Output = {{{2, 2}, 0, 32}}
};
static const CE_REQUEST Sha = {
    .Operation = CeSha256,
    .InputCount = 1, .OutputCount = 1,
    .Input = {{{2, 1}, 0, 3}},
    .Output = {{{2, 2}, 0, 32}}
};
#define MAP_COUNT (sizeof(Mappings) / sizeof(Mappings[0]))

static void TestValidate(void)
{
    CE_REQUEST request = Aes;
    CE_PLAN plan;
    CE_CAPABILITIES caps = Enabled;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeOk);
    assert(plan.InputBytes == 32 && plan.OutputBytes == 32 && plan.Key.Value == 7);
    assert(plan.Input[1].Start == 16 && plan.Input[1].End == 32);
    caps.Operations = 0;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeUnsupported);
    assert(!plan.InputBytes && !plan.Key.Value);
    caps = Enabled;
    caps.Alignment = 3;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    caps = Enabled;
    caps.MaxBytes = 31;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    caps = Enabled;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, NULL, &plan) == CeInvalid);
    CE_AUTHORIZED_KEY wrongKey = Key;
    wrongKey.KeyBytes = 32;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &wrongKey, &plan) == CeInvalid);
    request.Operation = CeDecryptAes128Cbc;
    caps.Operations |= CE_OP_MASK(CeDecryptAes128Cbc);
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    caps = Enabled;
    request = Aes;
    request.Input[1].Length = 15;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    request = Aes;
    request.Input[1].Offset = 17;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    request = Aes;
    request.Input[1].Offset = 0;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    request = Aes;
    request.Output[0].Mapping.Value = 4;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    request.Output[0].Mapping.Value = 5;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeOk);
    assert(plan.Output[0].Backing == 1 && plan.Output[0].Start == 128);
    request.Output[0].Mapping.Value = 1;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    request.Output[0].Mapping = (CE_TOKEN){3, 2};
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    request = Aes;
    request.Output[0].Length = 16;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    request = Aes;
    request.InputCount = CE_MAX_SEGMENTS + 1;
    assert(CeValidate(&caps, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);

    CE_MAPPING badMaps[MAP_COUNT];
    memcpy(badMaps, Mappings, sizeof(badMaps));
    badMaps[0].Offset = UINT64_MAX - 15;
    badMaps[0].BackingBytes = UINT64_MAX;
    assert(CeValidate(&caps, 2, &Aes, badMaps, MAP_COUNT, &Key, &plan) == CeInvalid);
    memcpy(badMaps, Mappings, sizeof(badMaps));
    badMaps[3].Token = badMaps[0].Token;
    assert(CeValidate(&caps, 2, &Aes, badMaps, MAP_COUNT, &Key, &plan) == CeInvalid);
}

static void TestHashShape(void)
{
    CE_REQUEST request = Sha;
    CE_PLAN plan;
    assert(CeValidate(&Enabled, 2, &request, Mappings, MAP_COUNT, NULL, &plan) == CeOk);
    assert(plan.InputBytes == 3 && plan.OutputBytes == 32 && !plan.Key.Value);
    request.Iv = Aes.Iv;
    assert(CeValidate(&Enabled, 2, &request, Mappings, MAP_COUNT, NULL, &plan) == CeInvalid);
    request = Sha;
    request.Key = Key.Token;
    assert(CeValidate(&Enabled, 2, &request, Mappings, MAP_COUNT, &Key, &plan) == CeInvalid);
    request = Sha;
    request.Input[0].Length = 0;
    assert(CeValidate(&Enabled, 2, &request, Mappings, MAP_COUNT, NULL, &plan) == CeInvalid);
    request = Sha;
    request.Output[0].Length = 31;
    assert(CeValidate(&Enabled, 2, &request, Mappings, MAP_COUNT, NULL, &plan) == CeInvalid);
}

static void CheckBytes(const CE_QUEUE *queue, unsigned char value)
{
    for (size_t i = 0; i < sizeof(queue->Scratch); ++i)
        assert(queue->Scratch[i] == value);
}

static void TestLifetime(void)
{
    CE_QUEUE queue = {0};
    CE_CAPABILITIES caps = Enabled;
    CE_PLAN plan;
    CE_COMPLETE complete;
    CE_TOKEN ticket, stale;
    size_t bytes = 0;
    unsigned char *scratch = NULL;

    caps.Operations = 0;
    assert(CeInitQueue(&queue, 1, caps) == CeOk);
    assert(CeEnqueue(&queue, &Sha, Mappings, MAP_COUNT, NULL, &ticket) == CeUnsupported);
    assert(CeClose(&queue, &complete) == CeOk && !complete.Ticket.Value);
    assert(CeInitQueue(&queue, 2, Enabled) == CeOk);
    assert(CeEnqueue(&queue, &Aes, Mappings, MAP_COUNT, &Key, &ticket) == CeOk);
    assert(CeGetScratch(&queue, ticket, &scratch, &bytes) == CeOk && bytes == CE_SCRATCH_BYTES);
    memset(scratch, 0x5a, bytes);
    assert(CeCancel(&queue, ticket, &complete) == CeOk && complete.Reason == CeCancelled);
    assert(!queue.Plan.Key.Value && complete.Ticket.Value == ticket.Value);
    CheckBytes(&queue, 0);
    assert(CeCancel(&queue, ticket, &complete) == CeNotFound);

    assert(CeEnqueue(&queue, &Aes, Mappings, MAP_COUNT, &Key, &ticket) == CeOk);
    assert(CeBegin(&queue, ticket, &plan) == CeOk && plan.Key.Value == Key.Token.Value);
    assert(CeGetScratch(&queue, ticket, &scratch, &bytes) == CeOk);
    memset(scratch, 0xa6, bytes);
    assert(CeRetire(&queue, ticket, CeNoEvidence, 0, &complete) == CeBusy);
    assert(CeClose(&queue, &complete) == CePending && !complete.Ticket.Value);
    assert(CeGetScratch(&queue, ticket, &scratch, &bytes) == CeBusy && !scratch && !bytes);
    assert(CeInitQueue(&queue, 3, Enabled) == CeBusy);
    stale = ticket;
    ++stale.Epoch;
    assert(CeRetire(&queue, stale, CeEngineDrained, 1, &complete) == CeNotFound);
    assert(CeRetire(&queue, ticket, CeTranslationIsolated, 1, &complete) == CeInvalid);
    CheckBytes(&queue, 0xa6);
    assert(CeRetire(&queue, ticket, CeTranslationIsolated, 0, &complete) == CeOk &&
           complete.Reason == CeCancelled && complete.Ticket.Value == ticket.Value);
    CheckBytes(&queue, 0);
    assert(CeRetire(&queue, ticket, CeEngineDrained, 1, &complete) == CeNotFound);
    assert(CeEnqueue(&queue, &Sha, Mappings, MAP_COUNT, NULL, &ticket) == CeClosed);
    assert(CeInitQueue(&queue, 2, Enabled) == CeInvalid);
    assert(CeInitQueue(&queue, 3, Enabled) == CeOk);
    assert(CeRetire(&queue, stale, CeEngineDrained, 1, &complete) == CeNotFound);

    CE_QUEUE drained = {0};
    assert(CeInitQueue(&drained, 2, Enabled) == CeOk);
    assert(CeEnqueue(&drained, &Sha, Mappings, MAP_COUNT, NULL, &ticket) == CeOk);
    assert(CeBegin(&drained, ticket, &plan) == CeOk);
    assert(CeGetScratch(&drained, ticket, &scratch, &bytes) == CeOk);
    memset(scratch, 0x3b, bytes);
    assert(CeRetire(&drained, ticket, CeEngineDrained, 0, &complete) == CeOk);
    assert(complete.Reason == CeFailed && !drained.Closed);
    CheckBytes(&drained, 0);
    assert(CeEnqueue(&drained, &Sha, Mappings, MAP_COUNT, NULL, &ticket) == CeOk);
    assert(CeBegin(&drained, ticket, &plan) == CeOk);
    assert(CeGetScratch(&drained, ticket, &scratch, &bytes) == CeOk);
    memset(scratch, 0xa1, bytes);
    assert(CeRetire(&drained, ticket, CeEngineDrained, 1, &complete) == CeOk);
    assert(complete.Reason == CeFinished);
    CheckBytes(&drained, 0);
}

int main(void)
{
    TestValidate();
    TestHashShape();
    TestLifetime();
    puts("PASS: CE operation/segment policy, mapped overlap, opaque key approval, cancellation and zeroization");
}
