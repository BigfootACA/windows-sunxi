/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "npu_core.h"
#include <string.h>

NPU_RESULT NpuInitialize(NPU_CORE *core, uint64_t epoch)
{
    if (!epoch)
        return NpuInvalid;
    memset(core, 0, sizeof(*core));
    core->Epoch = epoch;
    return NpuOk;
}

static uint64_t NewId(NPU_CORE *core)
{
    return core->LastId == UINT64_MAX ? 0 : ++core->LastId;
}

static uint32_t ElementBytes(const NPU_TENSOR_SCHEMA *schema)
{
    if (!schema->Rank || schema->Rank > NPU_MAX_RANK)
        return 0;
    for (uint32_t i = 0; i < NPU_MAX_RANK; ++i) {
        uint32_t dim = schema->Shape[i];
        if (i < schema->Rank ? (!dim || dim > NPU_MAX_DIMENSION) : dim != 0)
            return 0;
    }
    switch (schema->Element) {
    case NpuInt8:
    case NpuUint8:
        return 1;
    case NpuInt32:
        return 4;
    default:
        return 0;
    }
}

NPU_RESULT NpuTensorExtent(const NPU_TENSOR_SCHEMA *schema, const NPU_VIEW *view,
    uint64_t capacity, uint64_t *end)
{
    if (!schema || !view || !end)
        return NpuInvalid;
    *end = 0;
    uint64_t bytes = ElementBytes(schema);
    uint64_t extent = bytes;
    if (!bytes || view->Offset % bytes || capacity > NPU_MAX_MAPPING_BYTES)
        return NpuInvalid;

    for (uint32_t i = schema->Rank; i < NPU_MAX_RANK; ++i) {
        if (view->Stride[i])
            return NpuInvalid;
    }
    for (uint32_t i = schema->Rank; i > 0; --i) {
        uint64_t stride = view->Stride[i - 1];
        uint64_t count = schema->Shape[i - 1] - 1u;
        if (stride < extent || stride % bytes)
            return NpuInvalid;
        if (count && stride > (UINT64_MAX - extent) / count)
            return NpuOverflow;
        extent += count * stride;
    }
    if (view->Offset > UINT64_MAX - extent)
        return NpuOverflow;
    if (extent > NPU_MAX_TENSOR_BYTES || view->Offset + extent > capacity)
        return NpuInvalid;
    *end = view->Offset + extent;
    return NpuOk;
}

static const NPU_GRAPH_SPEC *FindGraph(const NPU_CORE *core, NPU_GRAPH graph)
{
    for (uint32_t i = 0; i < core->GraphCount; ++i) {
        if (graph.Value == core->Graphs[i].Id.Value)
            return &core->Graphs[i];
    }
    return NULL;
}

NPU_RESULT NpuRegisterGraph(NPU_CORE *core, const NPU_GRAPH_SPEC *graph)
{
    if (!core->Epoch || !graph || !graph->Id.Value || !graph->InputCount || !graph->OutputCount ||
        graph->InputCount >= NPU_MAX_PORTS || graph->OutputCount > NPU_MAX_PORTS - graph->InputCount)
        return NpuInvalid;
    if (core->Opened)
        return NpuClosed;
    if (FindGraph(core, graph->Id))
        return NpuInvalid;
    if (core->GraphCount == NPU_MAX_GRAPHS)
        return NpuNoSpace;

    uint32_t count = graph->InputCount + graph->OutputCount;
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const NPU_TENSOR_SCHEMA *schema = &graph->Ports[i];
        uint64_t extent = ElementBytes(schema);
        if (!extent)
            return NpuInvalid;
        for (uint32_t axis = 0; axis < schema->Rank; ++axis) {
            if (extent > NPU_MAX_TENSOR_BYTES / schema->Shape[axis])
                return NpuInvalid;
            extent *= schema->Shape[axis];
        }
        if (extent > NPU_MAX_JOB_BYTES - total)
            return NpuInvalid;
        total += extent;
    }
    core->Graphs[core->GraphCount++] = *graph;
    return NpuOk;
}

static NPU_SESSION_SLOT *FindSession(NPU_CORE *core, NPU_SESSION session)
{
    if (session.Value && session.Epoch == core->Epoch) {
        for (uint32_t i = 0; i < NPU_MAX_SESSIONS; ++i) {
            if (core->Sessions[i].Id.Value == session.Value)
                return &core->Sessions[i];
        }
    }
    return NULL;
}

NPU_RESULT NpuOpenSession(NPU_CORE *core, NPU_SESSION *session)
{
    *session = (NPU_SESSION){0};
    if (!core->Epoch)
        return NpuInvalid;
    for (uint32_t i = 0; i < NPU_MAX_SESSIONS; ++i) {
        if (core->Sessions[i].Id.Value)
            continue;
        NPU_SESSION_SLOT slot = { { NewId(core), core->Epoch }, 0 };
        if (!slot.Id.Value)
            return NpuOverflow;
        core->Sessions[i] = slot;
        core->Opened = 1;
        *session = slot.Id;
        return NpuOk;
    }
    return NpuNoSpace;
}

NPU_RESULT NpuCloseSession(NPU_CORE *core, NPU_SESSION session)
{
    NPU_SESSION_SLOT *slot = FindSession(core, session);
    if (!slot)
        return NpuNotFound;
    slot->Closing = 1;
    for (uint32_t i = 0; i < NPU_MAX_JOBS; ++i) {
        if (core->Jobs[i].Owner.Value == session.Value)
            return NpuBusy;
    }
    for (uint32_t i = 0; i < NPU_MAX_MAPPINGS; ++i) {
        if (core->Mappings[i].Owner.Value == session.Value)
            return NpuBusy;
    }
    memset(slot, 0, sizeof(*slot));
    return NpuOk;
}

static NPU_MAPPING_SLOT *FindMapping(NPU_CORE *core, NPU_SESSION owner, NPU_MAPPING mapping)
{
    if (mapping.Value && owner.Value && mapping.Epoch == core->Epoch && owner.Epoch == core->Epoch) {
        for (uint32_t i = 0; i < NPU_MAX_MAPPINGS; ++i) {
            NPU_MAPPING_SLOT *slot = &core->Mappings[i];
            if (slot->Id.Value == mapping.Value && slot->Owner.Value == owner.Value)
                return slot;
        }
    }
    return NULL;
}

NPU_RESULT NpuBindMapping(NPU_CORE *core, NPU_SESSION session, NPU_BACKING backing,
    uint64_t capacity, NPU_ACCESS access, NPU_MAPPING *mapping)
{
    *mapping = (NPU_MAPPING){0};
    NPU_SESSION_SLOT *owner = FindSession(core, session);
    if (!owner)
        return NpuNotFound;
    if (owner->Closing)
        return NpuClosed;
    if (!backing.Value || !capacity || capacity > NPU_MAX_MAPPING_BYTES ||
        (access != NpuRead && access != NpuWrite && access != NpuReadWrite))
        return NpuInvalid;

    NPU_MAPPING_SLOT *available = NULL;
    for (uint32_t i = 0; i < NPU_MAX_MAPPINGS; ++i) {
        NPU_MAPPING_SLOT *slot = &core->Mappings[i];
        if (slot->Backing.Value == backing.Value)
            return NpuBusy;
        if (!slot->Id.Value && !available)
            available = slot;
    }
    if (!available)
        return NpuNoSpace;
    NPU_MAPPING_SLOT entry = { { NewId(core), core->Epoch }, session, backing, capacity, access, 0, 0 };
    if (!entry.Id.Value)
        return NpuOverflow;
    *available = entry;
    *mapping = entry.Id;
    return NpuOk;
}

NPU_RESULT NpuUnbindMapping(NPU_CORE *core, NPU_SESSION session, NPU_MAPPING mapping)
{
    NPU_MAPPING_SLOT *slot = FindMapping(core, session, mapping);
    if (!slot)
        return NpuNotFound;
    slot->Retiring = 1;
    if (slot->Pins)
        return NpuBusy;
    memset(slot, 0, sizeof(*slot));
    return NpuOk;
}

static NPU_JOB_SLOT *FindJob(NPU_CORE *core, NPU_JOB job)
{
    if (job.Value && job.Epoch == core->Epoch) {
        for (uint32_t i = 0; i < NPU_MAX_JOBS; ++i) {
            if (core->Jobs[i].Work.Cookie.Job.Value == job.Value)
                return &core->Jobs[i];
        }
    }
    return NULL;
}

static int ViewConflict(const NPU_RESOLVED_VIEW *first, const NPU_RESOLVED_VIEW *second)
{
    return first->Backing.Value == second->Backing.Value &&
        (first->Access == NpuWrite || second->Access == NpuWrite) &&
        first->Start < second->End && second->Start < first->End;
}

static NPU_RESULT ResolveViews(NPU_CORE *core, NPU_JOB_SLOT *entry,
    const NPU_GRAPH_SPEC *graph, const NPU_VIEW *views)
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < entry->Work.PortCount; ++i) {
        const NPU_VIEW *view = &views[i];
        NPU_RESOLVED_VIEW *resolved = &entry->Work.Ports[i];
        NPU_MAPPING_SLOT *slot = FindMapping(core, entry->Owner, view->Mapping);
        NPU_ACCESS access = i < graph->InputCount ? NpuRead : NpuWrite;
        if (!slot)
            return NpuNotFound;
        if (slot->Retiring)
            return NpuClosed;
        if (!(slot->Access & access))
            return NpuInvalid;

        NPU_RESULT result = NpuTensorExtent(&graph->Ports[i], view, slot->Capacity, &resolved->End);
        if (result != NpuOk)
            return result;
        resolved->Start = view->Offset;
        uint64_t extent = resolved->End - resolved->Start;
        if (extent > NPU_MAX_JOB_BYTES - total)
            return NpuInvalid;
        total += extent;
        resolved->Backing = slot->Backing;
        resolved->Access = access;
        memcpy(resolved->Stride, view->Stride, sizeof(resolved->Stride));
        entry->MapSlots[i] = (uint32_t)(slot - core->Mappings);

        for (uint32_t j = 0; j < i; ++j) {
            if (ViewConflict(resolved, &entry->Work.Ports[j]))
                return NpuInvalid;
        }
    }
    return NpuOk;
}

NPU_RESULT NpuQueueJob(NPU_CORE *core, NPU_SESSION session, NPU_GRAPH graphId,
    const NPU_VIEW *views, uint32_t count, NPU_JOB *job)
{
    NPU_JOB_SLOT entry = {0};
    *job = (NPU_JOB){0};
    NPU_SESSION_SLOT *owner = FindSession(core, session);
    if (!owner)
        return NpuNotFound;
    if (owner->Closing)
        return NpuClosed;

    const NPU_GRAPH_SPEC *graph = FindGraph(core, graphId);
    if (!graph || !views || count != graph->InputCount + graph->OutputCount)
        return NpuInvalid;

    entry.Owner = session;
    entry.Work.Graph = graphId;
    entry.Work.PortCount = count;
    NPU_RESULT result = ResolveViews(core, &entry, graph, views);
    if (result != NpuOk)
        return result;

    for (uint32_t i = 0; i < NPU_MAX_JOBS; ++i) {
        if (core->Jobs[i].State != NpuJobEmpty)
            continue;
        entry.Work.Cookie.Job = (NPU_JOB){ NewId(core), core->Epoch };
        if (!entry.Work.Cookie.Job.Value)
            return NpuOverflow;
        entry.State = NpuJobQueued;
        for (uint32_t j = 0; j < count; ++j)
            ++core->Mappings[entry.MapSlots[j]].Pins;
        core->Jobs[i] = entry;
        *job = entry.Work.Cookie.Job;
        return NpuOk;
    }
    return NpuNoSpace;
}

static int ConflictsWithSubmitted(const NPU_CORE *core, const NPU_WORK *work)
{
    for (uint32_t i = 0; i < NPU_MAX_JOBS; ++i) {
        const NPU_JOB_SLOT *other = &core->Jobs[i];
        if (other->State != NpuJobSubmitted && other->State != NpuJobCancelPending)
            continue;
        for (uint32_t left = 0; left < work->PortCount; ++left) {
            for (uint32_t right = 0; right < other->Work.PortCount; ++right) {
                if (ViewConflict(&work->Ports[left], &other->Work.Ports[right]))
                    return 1;
            }
        }
    }
    return 0;
}

NPU_RESULT NpuMarkSubmitted(NPU_CORE *core, NPU_SESSION session, NPU_JOB job, NPU_WORK *work)
{
    memset(work, 0, sizeof(*work));
    NPU_JOB_SLOT *slot = FindJob(core, job);
    NPU_SESSION_SLOT *owner = FindSession(core, session);
    if (!slot || !owner || slot->Owner.Value != session.Value)
        return NpuNotFound;
    if (owner->Closing)
        return NpuClosed;
    if (slot->State != NpuJobQueued)
        return NpuBusy;
    for (uint32_t i = 0; i < slot->Work.PortCount; ++i) {
        if (core->Mappings[slot->MapSlots[i]].Retiring)
            return NpuClosed;
    }

    if (ConflictsWithSubmitted(core, &slot->Work))
        return NpuBusy;

    slot->Work.Cookie.Ticket = NewId(core);
    if (!slot->Work.Cookie.Ticket)
        return NpuOverflow;
    slot->State = NpuJobSubmitted;
    *work = slot->Work;
    return NpuOk;
}

static void ReleaseJob(NPU_CORE *core, NPU_JOB_SLOT *slot)
{
    for (uint32_t i = 0; i < slot->Work.PortCount; ++i)
        --core->Mappings[slot->MapSlots[i]].Pins;
    memset(slot, 0, sizeof(*slot));
}

NPU_RESULT NpuCancelJob(NPU_CORE *core, NPU_SESSION session, NPU_JOB job)
{
    NPU_JOB_SLOT *slot = FindJob(core, job);
    if (!slot || slot->Owner.Value != session.Value || session.Epoch != core->Epoch)
        return NpuNotFound;
    if (slot->State == NpuJobQueued) {
        ReleaseJob(core, slot);
        return NpuOk;
    }
    slot->State = NpuJobCancelPending;
    return NpuPending;
}

NPU_RESULT NpuRetireJob(NPU_CORE *core, NPU_COOKIE cookie, NPU_QUIESCENCE proof,
    int executionSucceeded, NPU_TERMINATION *termination)
{
    NPU_JOB_SLOT *slot = FindJob(core, cookie.Job);
    if (!slot || !cookie.Ticket || slot->Work.Cookie.Ticket != cookie.Ticket)
        return NpuNotFound;
    if (proof != NpuJobDmaDrained && proof != NpuMappingIsolationVerified)
        return NpuBusy;
    if (executionSucceeded && proof != NpuJobDmaDrained)
        return NpuInvalid;

    *termination = slot->State == NpuJobCancelPending ? NpuCancelled :
        executionSucceeded ? NpuCompleted : NpuFailed;
    ReleaseJob(core, slot);
    return NpuOk;
}
