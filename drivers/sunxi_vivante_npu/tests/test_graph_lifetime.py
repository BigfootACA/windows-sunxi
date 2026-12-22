# SPDX-License-Identifier: GPL-2.0-or-later
"""Interleave different approved synthetic programs on one simulated adapter."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import ctypes as ct
import gc
from pathlib import Path
import threading

import numpy as np
import onnxruntime as ort

from offline_suite import Offline, TEST_NAME
from test_epcontext import fixture, raw_inputs, reject_run
from run_epcontext import BoundGraph
from wrap_nbg import describe, wrap


def snapshots(lib):
    return np.array([lib.MockChecks(), lib.MockPasses(), lib.MockUploads(),
                     lib.MockReferences(), lib.MockMisses()], dtype=np.int64)


def checked(bound, network, nonce):
    # The two graphs have identical tensor layouts and differ only in the
    # per-descriptor test marker. Both the model and input must match.
    for i, x in enumerate(bound.inputs):
        x[:] = (np.arange(len(x), dtype=np.uint32)*3 + i*7 + nonce) & 255
    outputs = bound.run()
    for j, output in enumerate(reversed(outputs)):
        expected = np.resize(bound.inputs[(j+1) % 2], len(output))
        expected ^= (j + 19) ^ (0x65 if network else 0)
        if output != expected.tobytes():
            raise AssertionError(f"Wrong graph or input for client {nonce}, network {network}, output {j}")
    return sum(len(x) for x in outputs)


def run(lib, rounds):
    first = fixture(lib, 0x10020, 2, 3)
    tmp = ct.create_string_buffer(16384)
    n = lib.OfflineSecondFixture(tmp, len(tmp))
    assert n == len(first)
    second = tmp.raw[:n]
    assert first != second and describe(first) == describe(second)
    versions = [wrap(model, TEST_NAME) for model in [first, second]]
    layout = describe(first)
    options = Offline(lib).test
    options.log_severity_level = 4

    def create(which):
        session = ort.InferenceSession(versions[which], options)
        session.disable_fallback()
        assert TEST_NAME in session.get_providers()
        return BoundGraph(session, layout, raw_inputs(layout))

    a, b = create(0), create(1)
    assert lib.OfflineHandleCount() == 2
    before = snapshots(lib)
    for i in range(10):
        checked(a,0,i)
        checked(b,1,i)
    checks, passes, uploads, refs, misses = snapshots(lib) - before
    assert (checks,passes,uploads,refs,misses) == (20,40,2,18,0)
    # Revoke B on a hit, then check that a denied full upload does not
    # evict A's already approved graph or poison the other session.
    lib.OfflinePermit(1,0)
    before = snapshots(lib)
    reject_run(b, "authorization denied")
    checked(a,0,84)
    reject_run(b, "authorization denied")
    checked(a,0,85)
    checks, passes, uploads, refs, misses = snapshots(lib) - before
    assert (checks,passes,uploads,refs,misses) == (4,4,1,3,0)
    lib.OfflinePermit(1,1)
    checked(b,1,86)
    del b
    gc.collect()
    assert lib.OfflineHandleCount() == 1
    checked(a,0,87)
    before = snapshots(lib)
    lib.OfflineInvalidateGraph()
    checked(a,0,88)
    assert tuple(snapshots(lib) - before) == (1,2,1,1,1)
    del a
    gc.collect()
    assert lib.OfflineHandleCount() == 0
    print("PASS same-shape NBG switch, selective revocation, teardown and post-reset recovery")

    # Periodically replace one running session while others keep submitting.
    # Each worker owns its input and output bindings. The simulated KMD
    # serializes individual packets but permits interleaved miss/upload pairs.
    barrier = threading.Barrier(4, timeout=30)

    def client(number):
        verified = 0
        for epoch in range(rounds):
            which = (epoch+number) & 1
            current = create(which)
            try:
                barrier.wait()
                for i in range(32):
                    if not number and i == 11:
                        lib.OfflineInvalidateGraph()
                    verified += checked(current,which,number*37 + epoch*13 + i)
            finally:
                del current
        return verified

    before = snapshots(lib)
    with ThreadPoolExecutor(max_workers=4) as executor:
        results = list(executor.map(client,range(4)))
    gc.collect()
    checks, passes, uploads, refs, misses = snapshots(lib)-before
    expected = 4*rounds*32
    assert checks == expected and passes == expected*2
    assert uploads + refs == checks + misses
    assert uploads == 4*rounds + misses and refs > misses
    # Two graph identities fit simultaneously. Misses must be bounded
    # by the explicit invalidations and the number of live clients.
    assert rounds <= misses <= 4*rounds
    assert sum(results) == 508*expected and lib.OfflineHandleCount() == 0
    print(f"PASS NBG concurrency {4*rounds} sessions, {expected} runs, {passes} passes, "
          f"{sum(results)} verified bytes, 0 live handles")
    print(f"Observed uploads={uploads}, references={refs}, misses={misses}")
    assert 1 <= lib.MockImages() <= 2
    lib.MockFreeImages()
    assert lib.MockImages() == 0


def main():
    cli = argparse.ArgumentParser()
    cli.add_argument("library", type=Path)
    cli.add_argument("--rounds", type=int, default=8)
    args = cli.parse_args()
    if args.rounds < 1:
        cli.error("Use at least one session per worker")
    path = str(args.library.resolve(strict=True))
    lib = ct.CDLL(path)
    lib.OfflineNbgFixture.argtypes = [ct.c_void_p,ct.c_size_t,ct.c_uint32,ct.c_uint32,ct.c_uint32]
    lib.OfflineNbgFixture.restype = ct.c_uint32
    lib.OfflineSecondFixture.argtypes = [ct.c_void_p,ct.c_size_t]
    lib.OfflineSecondFixture.restype = ct.c_uint32
    lib.OfflinePermit.argtypes = [ct.c_uint,ct.c_uint]
    lib.OfflinePermit.restype = None
    lib.OfflineInvalidateGraph.restype = None
    lib.MockFreeImages.restype = None
    lib.ResetOfflineStats(2)
    ort.register_execution_provider_library(TEST_NAME, path)
    try:
        run(lib,args.rounds)
    finally:
        ort.unregister_execution_provider_library(TEST_NAME)


if __name__ == "__main__":
    main()
