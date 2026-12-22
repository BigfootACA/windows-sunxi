/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#ifndef UINT64_MAX
#define UINT64_MAX ((uint64_t)~0ULL)
#endif
#ifndef UINT64_C
#define UINT64_C(x) (x##ULL)
#endif
#else
#include <stddef.h>
#include <stdint.h>
#endif

#define NPU_MAX_SESSIONS 4u
#define NPU_MAX_MAPPINGS 32u
#define NPU_MAX_JOBS 16u
#define NPU_MAX_GRAPHS 4u
#define NPU_MAX_PORTS 8u
#define NPU_MAX_RANK 4u
#define NPU_MAX_DIMENSION 65535u
#define NPU_MAX_MAPPING_BYTES (UINT64_C(256) * 1024u * 1024u)
#define NPU_MAX_TENSOR_BYTES (UINT64_C(64) * 1024u * 1024u)
#define NPU_MAX_JOB_BYTES (UINT64_C(128) * 1024u * 1024u)

typedef struct { uint64_t Value; uint64_t Epoch; } NPU_SESSION;
typedef struct { uint64_t Value; uint64_t Epoch; } NPU_MAPPING;
typedef struct { uint64_t Value; uint64_t Epoch; } NPU_JOB;
typedef struct { uint64_t Value; } NPU_BACKING;
typedef struct { uint32_t Value; } NPU_GRAPH;

typedef enum {
    NpuOk, NpuInvalid, NpuNotFound, NpuClosed, NpuBusy, NpuPending,
    NpuNoSpace, NpuOverflow
} NPU_RESULT;

typedef enum { NpuInt8 = 1, NpuUint8, NpuInt32 } NPU_ELEMENT;
typedef enum { NpuRead = 1, NpuWrite = 2, NpuReadWrite = 3 } NPU_ACCESS;
typedef enum { NpuCompleted, NpuCancelled, NpuFailed } NPU_TERMINATION;
typedef enum { NpuNoProof, NpuJobDmaDrained, NpuMappingIsolationVerified } NPU_QUIESCENCE;

typedef struct {
    NPU_ELEMENT Element;
    uint32_t Rank;
    uint32_t Shape[NPU_MAX_RANK];
} NPU_TENSOR_SCHEMA;

typedef struct {
    NPU_GRAPH Id;
    uint32_t InputCount;
    uint32_t OutputCount;
    NPU_TENSOR_SCHEMA Ports[NPU_MAX_PORTS];
} NPU_GRAPH_SPEC;

typedef struct {
    NPU_MAPPING Mapping;
    uint64_t Offset;
    uint64_t Stride[NPU_MAX_RANK];
} NPU_VIEW;

typedef struct {
    NPU_BACKING Backing;
    uint64_t Start;
    uint64_t End;
    uint64_t Stride[NPU_MAX_RANK];
    NPU_ACCESS Access;
} NPU_RESOLVED_VIEW;

typedef struct {
    NPU_JOB Job;
    uint64_t Ticket;
} NPU_COOKIE;

typedef struct {
    NPU_COOKIE Cookie;
    NPU_GRAPH Graph;
    uint32_t PortCount;
    NPU_RESOLVED_VIEW Ports[NPU_MAX_PORTS];
} NPU_WORK;

typedef struct {
    NPU_SESSION Id;
    int Closing;
} NPU_SESSION_SLOT;

typedef struct {
    NPU_MAPPING Id;
    NPU_SESSION Owner;
    NPU_BACKING Backing;
    uint64_t Capacity;
    NPU_ACCESS Access;
    uint32_t Pins;
    int Retiring;
} NPU_MAPPING_SLOT;

typedef enum { NpuJobEmpty, NpuJobQueued, NpuJobSubmitted, NpuJobCancelPending } NPU_JOB_STATE;
typedef struct {
    NPU_SESSION Owner;
    NPU_JOB_STATE State;
    NPU_WORK Work;
    uint32_t MapSlots[NPU_MAX_PORTS];
} NPU_JOB_SLOT;

typedef struct {
    uint64_t Epoch;
    uint64_t LastId;
    int Opened;
    uint32_t GraphCount;
    NPU_GRAPH_SPEC Graphs[NPU_MAX_GRAPHS];
    NPU_SESSION_SLOT Sessions[NPU_MAX_SESSIONS];
    NPU_MAPPING_SLOT Mappings[NPU_MAX_MAPPINGS];
    NPU_JOB_SLOT Jobs[NPU_MAX_JOBS];
} NPU_CORE;

// Private transport-owned API. Serialize all calls for one core and never
// admit request-supplied session, backing or completion authority directly.
// The trusted allocator supplies one unique canonical token per backing,
// including aliases. Tokens have no relation to CPU or device addresses.
// Initialize new storage with a nonzero transport-owned epoch that is never reused.
NPU_RESULT NpuInitialize(NPU_CORE *core, uint64_t epoch);
NPU_RESULT NpuRegisterGraph(NPU_CORE *core, const NPU_GRAPH_SPEC *graph);
NPU_RESULT NpuOpenSession(NPU_CORE *core, NPU_SESSION *session);
NPU_RESULT NpuCloseSession(NPU_CORE *core, NPU_SESSION session);
NPU_RESULT NpuBindMapping(NPU_CORE *core, NPU_SESSION session, NPU_BACKING backing,
    uint64_t capacity, NPU_ACCESS access, NPU_MAPPING *mapping);
NPU_RESULT NpuUnbindMapping(NPU_CORE *core, NPU_SESSION session, NPU_MAPPING mapping);
NPU_RESULT NpuTensorExtent(const NPU_TENSOR_SCHEMA *schema, const NPU_VIEW *view,
    uint64_t capacity, uint64_t *end);
NPU_RESULT NpuQueueJob(NPU_CORE *core, NPU_SESSION session, NPU_GRAPH graph,
    const NPU_VIEW *views, uint32_t count, NPU_JOB *job);

// Records submission only. A trusted backend owns transaction start, stop
// and proof of DMA containment. This library neither maps nor starts a device.
NPU_RESULT NpuMarkSubmitted(NPU_CORE *core, NPU_SESSION session, NPU_JOB job, NPU_WORK *work);
NPU_RESULT NpuCancelJob(NPU_CORE *core, NPU_SESSION session, NPU_JOB job);
NPU_RESULT NpuRetireJob(NPU_CORE *core, NPU_COOKIE cookie, NPU_QUIESCENCE proof,
    int executionSucceeded, NPU_TERMINATION *termination);
