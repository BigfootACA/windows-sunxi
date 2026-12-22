/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef SIZE_T size_t;
#ifndef UINT64_C
#define UINT64_C(x) (x##ULL)
#endif
#ifndef UINT64_MAX
#define UINT64_MAX ((uint64_t)~0ULL)
#endif
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define CE_MAX_SEGMENTS 8u
#define CE_MAX_MAPPINGS 32u
#define CE_MAX_BYTES (UINT64_C(16) * 1024u * 1024u)
#define CE_SCRATCH_BYTES 64u

typedef enum { CeEncryptAes128Cbc, CeDecryptAes128Cbc, CeSha256 } CE_OPERATION;
#define CE_OP_MASK(op) (1u << (unsigned)(op))

typedef enum {
    CeOk, CeInvalid, CeUnsupported, CeNotFound, CeClosed, CeBusy, CePending, CeOverflow
} CE_RESULT;
typedef enum { CeRead = 1, CeWrite = 2, CeReadWrite = 3 } CE_ACCESS;
typedef struct { uint64_t Epoch, Value; } CE_TOKEN;

typedef struct {
    uint32_t Operations;
    uint32_t Alignment;
    uint64_t MaxBytes;
} CE_CAPABILITIES;

typedef struct {
    CE_TOKEN Token;
    uint64_t Backing;
    uint64_t BackingBytes;
    uint64_t Offset;
    uint64_t Length;
    CE_ACCESS Access;
} CE_MAPPING;

typedef struct {
    CE_TOKEN Mapping;
    uint64_t Offset, Length;
} CE_RANGE;

typedef struct {
    CE_TOKEN Token;
    uint32_t Operations;
    uint32_t KeyBytes;
} CE_AUTHORIZED_KEY;

typedef struct {
    CE_OPERATION Operation;
    CE_TOKEN Key;
    CE_RANGE Iv;
    uint32_t InputCount, OutputCount;
    CE_RANGE Input[CE_MAX_SEGMENTS], Output[CE_MAX_SEGMENTS];
} CE_REQUEST;

typedef struct {
    CE_TOKEN Mapping;
    uint64_t Backing;
    uint64_t Start, End;
} CE_SPAN;

typedef struct {
    CE_OPERATION Operation;
    CE_TOKEN Key;
    CE_SPAN Iv;
    uint32_t InputCount, OutputCount;
    CE_SPAN Input[CE_MAX_SEGMENTS], Output[CE_MAX_SEGMENTS];
    uint64_t InputBytes, OutputBytes;
} CE_PLAN;

typedef enum { CeIdle, CeQueued, CeSubmitted, CeCancelling } CE_STATE;
// Drained covers all engine accesses to this request. Isolation covers the
// old mappings only and cannot authorize another engine operation.
typedef enum { CeNoEvidence, CeEngineDrained, CeTranslationIsolated } CE_PROOF;
typedef enum { CeFinished, CeCancelled, CeFailed } CE_TERMINATION;

typedef struct {
    CE_TOKEN Ticket;
    CE_TERMINATION Reason;
} CE_COMPLETE;

typedef struct {
    uint64_t Epoch, LastTicket;
    CE_STATE State;
    int Closed;
    CE_CAPABILITIES Capabilities;
    CE_PLAN Plan;
    unsigned char Scratch[CE_SCRATCH_BYTES];
} CE_QUEUE;

// Private interface. The transport serializes queue and scratch access. It
// binds one owner per epoch and supplies trusted mappings and key authorization.
// Backing is a canonical allocation identity even for aliases, never an address.
CE_RESULT CeValidate(const CE_CAPABILITIES *caps, uint64_t epoch,
    const CE_REQUEST *request, const CE_MAPPING *mappings, size_t mappingCount,
    const CE_AUTHORIZED_KEY *key, CE_PLAN *plan);

// Initialize zeroed storage or a closed and drained queue, with a never reused
// epoch. Operations=0 is the disabled configuration. Nonzero capabilities
// require an independently authorized backend. This module starts no engine.
CE_RESULT CeInitQueue(CE_QUEUE *queue, uint64_t epoch, CE_CAPABILITIES caps);
CE_RESULT CeEnqueue(CE_QUEUE *queue, const CE_REQUEST *request,
    const CE_MAPPING *mappings, size_t mappingCount, const CE_AUTHORIZED_KEY *key,
    CE_TOKEN *ticket);
CE_RESULT CeBegin(CE_QUEUE *queue, CE_TOKEN ticket, CE_PLAN *plan);

// CPU-only owned scratch. Do not access it after cancelling or retiring work.
// It is not a descriptor, DMA buffer or persistent key store.
CE_RESULT CeGetScratch(CE_QUEUE *queue, CE_TOKEN ticket, unsigned char **bytes, size_t *length);
CE_RESULT CeCancel(CE_QUEUE *queue, CE_TOKEN ticket, CE_COMPLETE *complete);
CE_RESULT CeClose(CE_QUEUE *queue, CE_COMPLETE *complete);
CE_RESULT CeRetire(CE_QUEUE *queue, CE_TOKEN ticket, CE_PROOF proof,
    int executionSucceeded, CE_COMPLETE *complete);
