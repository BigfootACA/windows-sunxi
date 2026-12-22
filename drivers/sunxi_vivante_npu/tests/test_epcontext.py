# SPDX-License-Identifier: GPL-2.0-or-later
"""Use actual ONNX Runtime sessions and the CPU-only simulated KMT path."""
import argparse
import json
import tempfile
from concurrent.futures import ThreadPoolExecutor
import ctypes as ct
from pathlib import Path
import struct

import numpy as np
import onnxruntime as ort

from offline_suite import Offline, TEST_NAME
from run_epcontext import BoundGraph
from vip_test import graph
from wrap_nbg import describe, FORMATS, wrap, context_node


def fixture(dll, version, n, m):
    buf = ct.create_string_buffer(16384)
    size = dll.OfflineNbgFixture(buf, len(buf), version, n, m)
    assert 0 < size <= len(buf)
    return buf.raw[:size]


def valid(bound):
    result = bound.run()
    for index, raw in enumerate(reversed(result)):
        x = bound.inputs[(index+1) % len(bound.inputs)]
        expected = np.resize(x, len(raw)) ^ (index + 19)
        if expected.tobytes() != raw:
            raise ValueError(f"Incorrect port {index}")
    return sum(map(len, result))


def reject_run(bound, text):
    try:
        bound.run()
    except RuntimeError as error:
        if text not in str(error):
            raise
    else:
        raise AssertionError("Faulted EPContext accepted")
    for y in bound.outputs:
        assert np.all(y == 0xd1), "partial tensor escaped"


def raw_inputs(layout):
    result = []
    for _, kind, shape in layout[0]:
        width = next(w for code, w in FORMATS.values() if code == kind)
        result.append(np.arange(np.prod(shape)*width, dtype=np.uint8).tobytes())
    return result


def exercise(dll, opts):
    total = 0
    for version in [0x1001e, 0x10020]:
        for n, m in [(1,1), (1,3), (2,3), (16,16)]:
            blob = fixture(dll, version, n, m)
            layout = describe(blob)
            model = wrap(blob, TEST_NAME)
            s = ort.InferenceSession(model, opts)
            s.disable_fallback()
            assert TEST_NAME in s.get_providers()
            bound = BoundGraph(s, layout, raw_inputs(layout))
            count = dll.MockChecks()
            total += valid(bound)
            prepared = dll.MockPrepares()
            for code in [1, 2, 3, 4, 6]:
                submitted = dll.MockPasses()
                dll.MockFault(code)
                reject_run(bound, "authorization denied" if code == 1 else "execution failed")
                assert dll.MockPasses() - submitted == (0 if code == 1 else 2)
                dll.MockFault(0)
                bound.inputs[0][0] ^= 0x5a
                total += valid(bound)
                if code == 1:
                    assert dll.MockPrepares() == prepared
            assert dll.MockChecks() == count + 11
    print("PASS ORT EPContext 8 graphs, 40 failed runs, 48 verified runs, bytes", total)

    blob = fixture(dll,0x10020,2,3)
    layout = describe(blob)
    s = ort.InferenceSession(wrap(blob,TEST_NAME),opts)
    s.disable_fallback()
    def worker(seed):
        bound = BoundGraph(s, layout, raw_inputs(layout))
        bound.inputs[0][0] = seed
        return valid(bound)
    start = dll.MockPasses()
    uploads, references, checks, volume = dll.MockUploads(), dll.MockReferences(), dll.MockChecks(), dll.MockBytes()
    with ThreadPoolExecutor(max_workers=4) as pool:
        sizes = list(pool.map(worker, range(32)))
    assert dll.MockPasses() == start + 64 and dll.MockChecks() == checks + 32
    assert dll.MockUploads() == uploads + 1 and dll.MockReferences() == references + 31
    inputs = sum(map(len,raw_inputs(layout)))
    assert dll.MockBytes()-volume == len(blob) + 32*(80+inputs+sizes[0])
    print("PASS EPContext reuse 1 upload, 31 references, 32 authorization checks")
    print("PASS shared EPContext, four callers, 32 runs, bytes", sum(sizes))

    # Override the graph interface order while keeping the node's own
    # port order. The EP must map fused arguments by their value names.
    a, b = layout
    payload = b"VIPNBG01" + struct.pack("<I",len(blob)) + blob
    node = context_node(a,b,payload,TEST_NAME)
    reverse = graph([node], [], list(reversed(a)), list(reversed(b)), ms=True)
    s = ort.InferenceSession(reverse, opts)
    valid(BoundGraph(s,layout,raw_inputs(layout)))
    print("PASS EPContext reordered graph inputs and outputs")


def profile(dll):
    blob = fixture(dll, 0x10020, 2, 3)
    opts = Offline(dll).test
    opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_ALL
    layout = describe(blob)
    with tempfile.TemporaryDirectory() as folder:
        opts.enable_profiling = True
        opts.profile_file_prefix = str(Path(folder) / "context")
        s = ort.InferenceSession(wrap(blob, TEST_NAME), opts)
        s.disable_fallback()
        valid(BoundGraph(s, layout, raw_inputs(layout)))
        events = json.loads(Path(s.end_profiling()).read_text())
        providers = [e["args"]["provider"] for e in events
                     if e["cat"] == "Node" and e["args"].get("provider")]
        assert providers == [TEST_NAME], providers
        print("PASS optimized EPContext assigned to one simulated device node")


def reject_model(dll, opts):
    blob = fixture(dll,0x1001e,2,3)
    a,b = describe(blob)
    context = b"VIPNBG01" + struct.pack("<I",len(blob)) + blob
    def make(inputs=a, outputs=b, payload=context, source=TEST_NAME, embed=1):
        return graph([context_node(inputs,outputs,payload,source,embed)], [], inputs, outputs, ms=True)
    malformed = [
        make(source="OtherProvider"), make(embed=0, payload=b"unused-path.nb"),
        make(payload=b"BADMAGIC"+context[8:]), make(payload=context[:-1]),
        make(payload=context+b"x"), make(payload=context[:20]+b"bad!"+context[24:]),
        make(inputs=a[:1]), make(outputs=b[:1]),
        make(inputs=[("input0",3,(1,5)), a[1]]),
        make(inputs=[("input0",2,(5,1)), a[1]]),
        make(outputs=[("output0",2,(1,7)), *b[1:]]),
        make(outputs=[("output0",2,("unknown",6)), *b[1:]]),
    ]
    checks, submitted = dll.MockChecks(), dll.MockPasses()
    for i, model in enumerate(malformed):
        try:
            ort.InferenceSession(model, opts)
        except Exception as exc:
            if "fallback to CPU EP has been explicitly disabled" not in str(exc):
                raise
            continue
        raise AssertionError(f"Malformed context {i} accepted")
    assert dll.MockChecks() == checks and dll.MockPasses() == submitted
    print("PASS EPContext rejected", len(malformed), "invalid envelopes or bindings before submission")
    # An otherwise valid wrapper carries an unapproved model if a single
    # embedded model byte changes. This must reach authorization and fail.
    modified = bytearray(blob)
    modified[12] ^= 1
    s = ort.InferenceSession(wrap(bytes(modified), TEST_NAME), opts)
    reject_run(BoundGraph(s,(a,b),raw_inputs((a,b))), "authorization denied")
    assert dll.MockChecks() == checks + 1 and dll.MockPasses() == submitted
    print("PASS EPContext changed NBG denied before execution")


def real_files(dll, opts, directory):
    for model in sorted(directory.glob("*.nb*")):
        blob = model.read_bytes()
        if blob[:4] != b"VPMN" or struct.unpack_from("<I",blob,8)[0] != 0x1000003b:
            continue
        # Actual fixture files are never approved by this simulated device.
        layout = describe(blob)
        count, submitted = dll.MockChecks(), dll.MockPasses()
        s = ort.InferenceSession(wrap(blob, TEST_NAME),opts)
        reject_run(BoundGraph(s,layout,raw_inputs(layout)), "authorization denied")
        assert dll.MockChecks() == count + 1 and dll.MockPasses() == submitted
        print("PASS EPContext real file accepted for partitioning and denied by simulated policy", model.name)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("library", type=Path)
    parser.add_argument("--fixtures", type=Path)
    args = parser.parse_args()
    path = str(args.library.resolve(strict=True))
    dll = ct.CDLL(path)
    dll.OfflineNbgFixture.argtypes = [ct.c_void_p,ct.c_size_t,ct.c_uint32,ct.c_uint32,ct.c_uint32]
    dll.OfflineNbgFixture.restype = ct.c_uint32
    dll.MockBytes.restype = ct.c_uint64
    dll.MockFault.argtypes = [ct.c_uint32]
    dll.MockFault.restype = None
    dll.ResetOfflineStats(2)
    ort.register_execution_provider_library(TEST_NAME,path)
    try:
        opts = Offline(dll).test
        opts.log_severity_level = 4
        exercise(dll,opts)
        profile(dll)
        reject_model(dll,opts)
        if args.fixtures:
            real_files(dll,opts,args.fixtures)
    finally:
        ort.unregister_execution_provider_library(TEST_NAME)


if __name__ == "__main__":
    main()
