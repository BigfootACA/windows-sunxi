/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "npu_core.h"
#include <assert.h>
#include <stdio.h>

static const NPU_GRAPH_SPEC Graph = {
    .Id = {3},
    .InputCount = 1,
    .OutputCount = 1,
    .Ports = {
        {.Element = NpuInt8,  .Rank = 2, .Shape = { 2, 4 }},
        {.Element = NpuInt32, .Rank = 2, .Shape = { 2, 2 }},
    },
};

static void TestExtent(void)
{
    uint64_t end = 0;
    NPU_TENSOR_SCHEMA schema = { .Element = NpuInt8, .Rank = 4, .Shape = { 1, 3, 4, 5 } };
    NPU_VIEW view = { .Stride = { 128, 32, 8, 1 } };
    assert(NpuTensorExtent(&schema, &view, 96, &end) == NpuOk && end == 93);
    assert(NpuTensorExtent(&schema, &view, 92, &end) == NpuInvalid && end == 0);
    schema = Graph.Ports[1];
    view = (NPU_VIEW){ .Offset = 4, .Stride = { 16, 4 } };
    assert(NpuTensorExtent(&schema, &view, 28, &end) == NpuOk && end == 28);
    view.Offset = 2;
    assert(NpuTensorExtent(&schema, &view, 28, &end) == NpuInvalid);
    view.Offset = 4;
    view.Stride[0] = 4;
    assert(NpuTensorExtent(&schema, &view, 28, &end) == NpuInvalid);
    view.Stride[0] = 16;
    schema.Shape[2] = 1;
    assert(NpuTensorExtent(&schema, &view, 28, &end) == NpuInvalid);
    schema = (NPU_TENSOR_SCHEMA){ .Element = NpuUint8, .Rank = 1, .Shape = { 3 } };
    view = (NPU_VIEW){ .Stride = { UINT64_MAX } };
    assert(NpuTensorExtent(&schema, &view, 128, &end) == NpuOverflow);
    view = (NPU_VIEW){ .Offset = UINT64_MAX, .Stride = { 1 } };
    assert(NpuTensorExtent(&schema, &view, 128, &end) == NpuOverflow);
}

static void TestQueueAndCancel(void)
{
    NPU_CORE core;
    NPU_SESSION owner, other;
    NPU_MAPPING input, output, foreign, unused;
    NPU_JOB queued, active, conflicting, unaccepted;
    NPU_WORK work, rejected;
    NPU_TERMINATION outcome;

    assert(NpuInitialize(&core, 10) == NpuOk);
    NPU_GRAPH_SPEC invalid = Graph;
    invalid.InputCount = UINT32_MAX;
    assert(NpuRegisterGraph(&core, &invalid) == NpuInvalid);
    invalid = Graph;
    invalid.Ports[0].Shape[0] = invalid.Ports[0].Shape[1] = NPU_MAX_DIMENSION;
    assert(NpuRegisterGraph(&core, &invalid) == NpuInvalid);
    assert(NpuRegisterGraph(&core, &Graph) == NpuOk);
    invalid = Graph;
    invalid.Id.Value++;
    assert(NpuOpenSession(&core, &owner) == NpuOk);
    assert(NpuOpenSession(&core, &other) == NpuOk);
    assert(NpuRegisterGraph(&core, &invalid) == NpuClosed);
    assert(NpuBindMapping(&core, owner, (NPU_BACKING){1}, 128, NpuRead, &input) == NpuOk);
    assert(NpuBindMapping(&core, owner, (NPU_BACKING){2}, 128, NpuReadWrite, &output) == NpuOk);
    assert(NpuBindMapping(&core, other, (NPU_BACKING){3}, 128, NpuReadWrite, &foreign) == NpuOk);
    assert(NpuBindMapping(&core, other, (NPU_BACKING){2}, 128, NpuReadWrite, &unused) == NpuBusy);
    assert(NpuBindMapping(&core, other, (NPU_BACKING){4}, NPU_MAX_MAPPING_BYTES + 1, NpuRead,
           &unused) == NpuInvalid && !unused.Value);

    NPU_VIEW views[2] = {
        { .Mapping = input, .Stride = { 8, 1 } },
        { .Mapping = output, .Stride = { 16, 4 } },
    };
    assert(NpuQueueJob(&core, owner, Graph.Id, views, 1, &unaccepted) == NpuInvalid);
    views[1].Mapping = foreign;
    assert(NpuQueueJob(&core, owner, Graph.Id, views, 2, &unaccepted) == NpuNotFound);
    views[1].Mapping = input;
    assert(NpuQueueJob(&core, owner, Graph.Id, views, 2, &unaccepted) == NpuInvalid);
    views[0].Mapping = views[1].Mapping = output;
    assert(NpuQueueJob(&core, owner, Graph.Id, views, 2, &unaccepted) == NpuInvalid);
    views[1].Offset = 32;
    assert(NpuQueueJob(&core, owner, Graph.Id, views, 2, &queued) == NpuOk);
    assert(NpuCancelJob(&core, other, queued) == NpuNotFound);
    assert(NpuCancelJob(&core, owner, queued) == NpuOk);
    assert(NpuCancelJob(&core, owner, queued) == NpuNotFound);

    views[0].Mapping = input;
    views[1].Offset = 0;
    assert(NpuQueueJob(&core, owner, Graph.Id, views, 2, &active) == NpuOk);
    assert(NpuQueueJob(&core, owner, Graph.Id, views, 2, &conflicting) == NpuOk);
    assert(NpuMarkSubmitted(&core, owner, active, &work) == NpuOk);
    assert(work.Graph.Value == Graph.Id.Value && work.PortCount == 2);
    assert(work.Ports[1].End == 24 && work.Ports[1].Backing.Value == 2);
    assert(NpuMarkSubmitted(&core, owner, conflicting, &rejected) == NpuBusy && !rejected.Cookie.Ticket);

    assert(NpuCancelJob(&core, owner, active) == NpuPending);
    assert(NpuCancelJob(&core, owner, active) == NpuPending);
    assert(NpuMarkSubmitted(&core, owner, conflicting, &rejected) == NpuBusy);
    assert(NpuRetireJob(&core, work.Cookie, NpuNoProof, 0, &outcome) == NpuBusy);
    NPU_COOKIE stale = work.Cookie;
    stale.Ticket++;
    assert(NpuRetireJob(&core, stale, NpuJobDmaDrained, 1, &outcome) == NpuNotFound);
    stale = work.Cookie;
    stale.Job.Epoch++;
    assert(NpuRetireJob(&core, stale, NpuJobDmaDrained, 1, &outcome) == NpuNotFound);
    assert(NpuUnbindMapping(&core, owner, input) == NpuBusy);
    assert(NpuMarkSubmitted(&core, owner, conflicting, &rejected) == NpuClosed);
    assert(NpuCloseSession(&core, owner) == NpuBusy);
    assert(NpuQueueJob(&core, owner, Graph.Id, views, 2, &unaccepted) == NpuClosed);
    assert(NpuRetireJob(&core, work.Cookie, NpuMappingIsolationVerified, 1, &outcome) == NpuInvalid);
    assert(NpuRetireJob(&core, work.Cookie, NpuMappingIsolationVerified, 0, &outcome) == NpuOk);
    assert(outcome == NpuCancelled);
    assert(NpuRetireJob(&core, work.Cookie, NpuJobDmaDrained, 1, &outcome) == NpuNotFound);
    assert(NpuUnbindMapping(&core, owner, input) == NpuBusy);
    assert(NpuCancelJob(&core, owner, conflicting) == NpuOk);
    assert(NpuUnbindMapping(&core, owner, input) == NpuOk);
    assert(NpuUnbindMapping(&core, owner, output) == NpuOk);
    assert(NpuCloseSession(&core, owner) == NpuOk);
    assert(NpuCloseSession(&core, owner) == NpuNotFound);
    assert(NpuUnbindMapping(&core, other, foreign) == NpuOk);
    assert(NpuCloseSession(&core, other) == NpuOk);
}

static void TestLimitAndEpoch(void)
{
    NPU_CORE core;
    NPU_SESSION session, old;
    NPU_MAPPING input, output;
    NPU_JOB jobs[NPU_MAX_JOBS], job;
    NPU_WORK work;
    NPU_TERMINATION termination;

    assert(NpuInitialize(&core, 81) == NpuOk);
    assert(NpuOpenSession(&core, &old) == NpuOk);
    assert(NpuCloseSession(&core, old) == NpuOk);
    assert(NpuInitialize(&core, 82) == NpuOk);
    assert(NpuRegisterGraph(&core, &Graph) == NpuOk);
    assert(NpuOpenSession(&core, &session) == NpuOk && session.Value == old.Value);
    assert(NpuCloseSession(&core, old) == NpuNotFound);
    assert(NpuBindMapping(&core, session, (NPU_BACKING){1}, 128, NpuRead, &input) == NpuOk);
    assert(NpuBindMapping(&core, session, (NPU_BACKING){2}, 128, NpuWrite, &output) == NpuOk);
    const NPU_VIEW views[2] = {
        { .Mapping = input, .Stride = { 4, 1 } },
        { .Mapping = output, .Stride = { 8, 4 } },
    };
    for (uint32_t i = 0; i < NPU_MAX_JOBS; ++i)
        assert(NpuQueueJob(&core, session, Graph.Id, views, 2, &jobs[i]) == NpuOk);
    assert(NpuQueueJob(&core, session, Graph.Id, views, 2, &job) == NpuNoSpace && !job.Value);
    assert(NpuMarkSubmitted(&core, session, jobs[0], &work) == NpuOk);
    assert(NpuRetireJob(&core, work.Cookie, NpuJobDmaDrained, 1, &termination) == NpuOk);
    assert(termination == NpuCompleted);
    for (uint32_t i = 1; i < NPU_MAX_JOBS; ++i)
        assert(NpuCancelJob(&core, session, jobs[i]) == NpuOk);
    assert(NpuUnbindMapping(&core, session, input) == NpuOk);
    assert(NpuUnbindMapping(&core, session, output) == NpuOk);
    assert(NpuCloseSession(&core, session) == NpuOk);
}

int main(void)
{
    TestExtent();
    TestQueueAndCancel();
    TestLimitAndEpoch();
    puts("PASS: native NPU graph bounds, typed ownership, hazard checks, cancel and fenced retirement");
}
