/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ce_core.h"
#include <string.h>

#define CE_KNOWN_OPERATIONS (CE_OP_MASK(CeEncryptAes128Cbc) | \
    CE_OP_MASK(CeDecryptAes128Cbc) | CE_OP_MASK(CeSha256))

static int SameToken(CE_TOKEN first, CE_TOKEN second)
{
    return first.Epoch == second.Epoch && first.Value == second.Value;
}

static int ValidCaps(const CE_CAPABILITIES *caps)
{
    return caps && !(caps->Operations & ~CE_KNOWN_OPERATIONS) &&
        caps->Alignment && caps->Alignment <= 64 &&
        !(caps->Alignment & (caps->Alignment - 1u)) &&
        caps->MaxBytes && caps->MaxBytes <= CE_MAX_BYTES;
}

static CE_RESULT Resolve(const CE_MAPPING *mappings, size_t mappingCount,
    uint64_t epoch, const CE_RANGE *range, CE_ACCESS access, uint32_t alignment,
    CE_SPAN *span)
{
    if (range->Mapping.Epoch != epoch || !range->Mapping.Value || !range->Length)
        return CeInvalid;

    const CE_MAPPING *found = NULL;
    for (size_t i = 0; i < mappingCount; ++i) {
        if (!SameToken(mappings[i].Token, range->Mapping))
            continue;
        if (found)
            return CeInvalid;
        found = &mappings[i];
    }
    if (!found)
        return CeNotFound;
    if (!found->Backing || !found->Length ||
        (found->Access != CeRead && found->Access != CeWrite && found->Access != CeReadWrite) ||
        !(found->Access & access) || found->Offset > found->BackingBytes ||
        found->Length > found->BackingBytes - found->Offset ||
        range->Offset > found->Length || range->Length > found->Length - range->Offset)
        return CeInvalid;

    uint64_t start = found->Offset + range->Offset;
    if (start % alignment)
        return CeInvalid;
    *span = (CE_SPAN){found->Token, found->Backing, start, start + range->Length};
    return CeOk;
}

static int Overlaps(const CE_SPAN *first, const CE_SPAN *second)
{
    return first->Backing == second->Backing &&
        first->Start < second->End && second->Start < first->End;
}

static CE_RESULT ResolveList(const CE_CAPABILITIES *caps, uint64_t epoch,
    const CE_MAPPING *mappings, size_t mappingCount, const CE_RANGE *ranges,
    uint32_t count, CE_ACCESS access, uint32_t segmentUnit, CE_SPAN *spans, uint64_t *total)
{
    for (uint32_t i = 0; i < count; ++i) {
        if (ranges[i].Length % segmentUnit || ranges[i].Length > caps->MaxBytes - *total)
            return CeInvalid;
        CE_RESULT status = Resolve(mappings, mappingCount, epoch, &ranges[i],
            access, caps->Alignment, &spans[i]);
        if (status != CeOk)
            return status;
        for (uint32_t j = 0; j < i; ++j) {
            if (Overlaps(&spans[i], &spans[j]))
                return CeInvalid;
        }
        *total += ranges[i].Length;
    }
    return CeOk;
}

CE_RESULT CeValidate(const CE_CAPABILITIES *caps, uint64_t epoch,
    const CE_REQUEST *request, const CE_MAPPING *mappings, size_t mappingCount,
    const CE_AUTHORIZED_KEY *key, CE_PLAN *plan)
{
    memset(plan, 0, sizeof(*plan));
    if (!ValidCaps(caps) || !epoch || !request || !mappings || !mappingCount ||
        mappingCount > CE_MAX_MAPPINGS || !request->InputCount || request->InputCount > CE_MAX_SEGMENTS ||
        !request->OutputCount || request->OutputCount > CE_MAX_SEGMENTS)
        return CeInvalid;

    uint32_t unit;
    switch (request->Operation) {
    case CeEncryptAes128Cbc:
    case CeDecryptAes128Cbc:
        unit = 16;
        break;
    case CeSha256:
        unit = 1;
        break;
    default:
        return CeUnsupported;
    }
    const uint32_t operation = CE_OP_MASK(request->Operation);
    if (!(caps->Operations & operation))
        return CeUnsupported;

    CE_PLAN checked = {0};
    checked.Operation = request->Operation;
    checked.InputCount = request->InputCount;
    checked.OutputCount = request->OutputCount;
    CE_RESULT status;
    if (request->Operation == CeSha256) {
        if (request->Key.Value || request->Key.Epoch || request->Iv.Mapping.Value ||
            request->Iv.Mapping.Epoch || request->Iv.Offset || request->Iv.Length ||
            request->OutputCount != 1 || request->Output[0].Length != 32)
            return CeInvalid;
    } else {
        if (!key || request->Key.Epoch != epoch || !request->Key.Value ||
            !SameToken(request->Key, key->Token) || !(key->Operations & operation) ||
            key->KeyBytes != 16 || request->Iv.Length != 16)
            return CeInvalid;
        status = Resolve(mappings, mappingCount, epoch, &request->Iv,
            CeRead, caps->Alignment, &checked.Iv);
        if (status != CeOk)
            return status;
        checked.Key = request->Key;
    }

    status = ResolveList(caps, epoch, mappings, mappingCount, request->Input,
        request->InputCount, CeRead, unit, checked.Input, &checked.InputBytes);
    if (status != CeOk)
        return status;
    status = ResolveList(caps, epoch, mappings, mappingCount, request->Output,
        request->OutputCount, CeWrite, unit, checked.Output, &checked.OutputBytes);
    if (status != CeOk)
        return status;
    if (request->Operation != CeSha256 && checked.InputBytes != checked.OutputBytes)
        return CeInvalid;

    for (uint32_t i = 0; i < checked.OutputCount; ++i) {
        if (Overlaps(&checked.Output[i], &checked.Iv))
            return CeInvalid;
        for (uint32_t j = 0; j < checked.InputCount; ++j) {
            if (Overlaps(&checked.Output[i], &checked.Input[j]))
                return CeInvalid;
        }
    }
    *plan = checked;
    return CeOk;
}

static void ZeroScratch(CE_QUEUE *queue)
{
    volatile unsigned char *byte = queue->Scratch;
    for (size_t i = 0; i < sizeof(queue->Scratch); ++i)
        byte[i] = 0;
}

CE_RESULT CeInitQueue(CE_QUEUE *queue, uint64_t epoch, CE_CAPABILITIES caps)
{
    if (!epoch || epoch == queue->Epoch || !ValidCaps(&caps))
        return CeInvalid;
    if (queue->State != CeIdle || (queue->Epoch && !queue->Closed))
        return CeBusy;
    memset(queue, 0, sizeof(*queue));
    queue->Epoch = epoch;
    queue->Capabilities = caps;
    return CeOk;
}

static int Current(const CE_QUEUE *queue, CE_TOKEN ticket)
{
    return queue->State != CeIdle && ticket.Epoch == queue->Epoch &&
        ticket.Value && ticket.Value == queue->LastTicket;
}

CE_RESULT CeEnqueue(CE_QUEUE *queue, const CE_REQUEST *request,
    const CE_MAPPING *mappings, size_t mappingCount, const CE_AUTHORIZED_KEY *key, CE_TOKEN *ticket)
{
    *ticket = (CE_TOKEN){0};
    if (!queue->Epoch || queue->Closed)
        return CeClosed;
    if (queue->State != CeIdle)
        return CeBusy;
    if (queue->LastTicket == UINT64_MAX)
        return CeOverflow;

    CE_RESULT status = CeValidate(&queue->Capabilities, queue->Epoch,
        request, mappings, mappingCount, key, &queue->Plan);
    if (status != CeOk)
        return status;
    queue->State = CeQueued;
    *ticket = (CE_TOKEN){queue->Epoch, ++queue->LastTicket};
    return CeOk;
}

CE_RESULT CeBegin(CE_QUEUE *queue, CE_TOKEN ticket, CE_PLAN *plan)
{
    memset(plan, 0, sizeof(*plan));
    if (!Current(queue, ticket))
        return CeNotFound;
    if (queue->Closed)
        return CeClosed;
    if (queue->State != CeQueued)
        return CeBusy;
    queue->State = CeSubmitted;
    *plan = queue->Plan;
    return CeOk;
}

CE_RESULT CeGetScratch(CE_QUEUE *queue, CE_TOKEN ticket, unsigned char **bytes, size_t *length)
{
    *bytes = NULL;
    *length = 0;
    if (!Current(queue, ticket))
        return CeNotFound;
    if (queue->State == CeCancelling)
        return CeBusy;
    *bytes = queue->Scratch;
    *length = sizeof(queue->Scratch);
    return CeOk;
}

static void Terminal(CE_QUEUE *queue, CE_TERMINATION reason, CE_COMPLETE *complete)
{
    ZeroScratch(queue);
    memset(&queue->Plan, 0, sizeof(queue->Plan));
    queue->State = CeIdle;
    *complete = (CE_COMPLETE){{queue->Epoch, queue->LastTicket}, reason};
}

CE_RESULT CeCancel(CE_QUEUE *queue, CE_TOKEN ticket, CE_COMPLETE *complete)
{
    memset(complete, 0, sizeof(*complete));
    if (!Current(queue, ticket))
        return CeNotFound;
    if (queue->State == CeQueued) {
        Terminal(queue, CeCancelled, complete);
        return CeOk;
    }
    queue->State = CeCancelling;
    return CePending;
}

CE_RESULT CeClose(CE_QUEUE *queue, CE_COMPLETE *complete)
{
    queue->Closed = 1;
    memset(complete, 0, sizeof(*complete));
    if (queue->State == CeIdle)
        return CeOk;
    return CeCancel(queue, (CE_TOKEN){queue->Epoch, queue->LastTicket}, complete);
}

CE_RESULT CeRetire(CE_QUEUE *queue, CE_TOKEN ticket, CE_PROOF proof,
    int executionSucceeded, CE_COMPLETE *complete)
{
    memset(complete, 0, sizeof(*complete));
    if (!Current(queue, ticket))
        return CeNotFound;
    if (queue->State == CeQueued || (proof != CeEngineDrained && proof != CeTranslationIsolated))
        return CeBusy;
    if (executionSucceeded && proof != CeEngineDrained)
        return CeInvalid;
    if (proof == CeTranslationIsolated)
        queue->Closed = 1;

    CE_TERMINATION reason = CeFailed;
    if (queue->State == CeCancelling)
        reason = CeCancelled;
    else if (executionSucceeded)
        reason = CeFinished;
    Terminal(queue, reason, complete);
    return CeOk;
}
