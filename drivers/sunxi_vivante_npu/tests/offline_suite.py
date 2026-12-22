# SPDX-License-Identifier: GPL-2.0-or-later
"""Linux CPU simulation of the VIP command builder. No hardware counters."""
import argparse
import ctypes as ct
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import sys
import tempfile

import numpy as np
import onnxruntime as ort

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "winml_ep"))
import run_dynamic
import run_chain
import run_tiles
import run_geometry
import run_matrix
import run_ops
from run_qconv import MODEL

TEST_NAME = "SunxiVipOfflineTest"
MODEL_SHA = "cc028fe6cae7bc11a4ff53cfc9b79c920e8be65ce33a904ec3e2a8f66d77f95f"
SAMPLE_SHA = "cc7db8389b765fc16337f7add58d216ebec261f0cdfd45107b25370c439257c4"


class Offline:
    def __init__(self, dll):
        self.dll = dll
        self.cpu = ort.SessionOptions()
        self.test = ort.SessionOptions()
        self.outputs = self.cases = 0
        for opt in (self.cpu, self.test):
            opt.intra_op_num_threads = 1
            opt.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
        devices = [d for d in ort.get_ep_devices() if d.ep_name == TEST_NAME]
        if len(devices) != 1 or devices[0].device.type != ort.OrtHardwareDeviceType.CPU:
            raise RuntimeError("Missing the CPU-only offline test provider")
        self.test.add_session_config_entry("session.disable_cpu_ep_fallback", "1")
        self.test.add_provider_for_devices(devices, {})

    def stats(self):
        counters = (ct.c_uint64 * 5)()
        self.dll.GetOfflineStats(counters)
        return dict(zip(("calls", "tiles", "batches", "fe_submits", "packet_bytes"), counters))

    def sessions(self, model):
        reference = ort.InferenceSession(model, self.cpu, providers=["CPUExecutionProvider"])
        simulation = ort.InferenceSession(model, self.test)
        simulation.disable_fallback()
        if TEST_NAME not in simulation.get_providers():
            raise RuntimeError("Offline test provider was not selected")
        return reference, simulation

    def compare(self, title, sessions, feed, minimum=2, atol=0, oracle=None):
        reference, test = sessions
        expected = reference.run(None, feed)[0] if oracle is None else oracle
        start = self.stats()
        actual = test.run(None, feed)[0]
        end = self.stats()
        if end["fe_submits"] - start["fe_submits"] < minimum:
            raise RuntimeError(f"{title}: missing modeled submissions")
        if actual.shape != expected.shape or actual.dtype != expected.dtype:
            raise AssertionError((title, actual.shape, actual.dtype, expected.shape, expected.dtype))
        if atol:
            np.testing.assert_allclose(actual, expected, atol=atol, rtol=0, err_msg=title)
        else:
            np.testing.assert_array_equal(actual, expected, err_msg=title)
        self.outputs += actual.size
        self.cases += 1
        return actual


def check_groups(board, single):
    """Check tile totals and group totals independently of byte equality."""
    rng = np.random.default_rng(9000)
    caps = 0 if single else 1 << 9
    for ci, co, h, w, pad, groups in run_tiles.CASES:
        model = run_tiles.make_model(ci, co, h, w, pad, groups)
        x = rng.integers(89, 160, size=(1, ci, h, w), dtype=np.uint8)
        if ci == 3 and groups == 1:
            x[0, :, 0, 0] = (223, 221, 123)
        pair = board.sessions(model)
        before = board.stats()
        y = board.compare("tiled", pair, {"x": x})
        after = board.stats()
        n, groups_expected = run_tiles.tile_groups(ci // groups, co, *y.shape[2:], caps)
        assert after["tiles"] - before["tiles"] == n
        assert after["fe_submits"] - before["fe_submits"] == 2 * groups_expected
        if ci == 3 and groups == 1:
            assert int(y[0, 0, 0, 0]) == 121
    pair = board.sessions(run_chain.network())
    expected = sum(run_tiles.tile_groups(d, m, 47, 51, caps)[1] for d, m in [(3, 4), (4, 2)])
    for seed in (42, 73):
        x = np.random.default_rng(seed).integers(101, 156, (1, 3, 47, 51), dtype=np.uint8)
        before = board.stats()
        board.compare("two-layer", pair, {"x": x})
        after = board.stats()
        assert after["tiles"] - before["tiles"] == 42
        assert after["fe_submits"] - before["fe_submits"] == 2 * expected
    print("PASS 12 tiled graphs, two chain inputs, exact transfer counts")


def check_faults(board, single):
    """One KMT request per graph. Check caller-owned memory even on ORT failure."""
    fault = board.dll.InjectOfflineFault
    fault.argtypes = [ct.c_int]
    fault.restype = None
    rng = np.random.default_rng(913)
    cases = [(8, 8, 1)] if single else [(8, 8, 1), (60, 60, 4), (8, 240, 8)]
    for h, w, tiles in cases:
        reference, session = board.sessions(run_tiles.make_model(1, 1, h, w, 1, 1))
        x = rng.integers(89, 160, size=(1, 1, h, w), dtype=np.uint8)
        output = np.full_like(x, 0xd7)
        binding = session.io_binding()
        binding.bind_cpu_input("x", x)
        binding.bind_output("y", "cpu", 0, output.dtype, output.shape, output.ctypes.data)
        # Start with a valid request so an old compact request ID is nonzero.
        session.run_with_iobinding(binding)
        np.testing.assert_array_equal(output, reference.run(None, {"x": x})[0])
        for kind in range(1, 6):
            output.fill(0xd7)
            x[:] = rng.integers(89, 160, size=x.shape, dtype=np.uint8)
            before = board.stats()
            fault(kind)
            try:
                session.run_with_iobinding(binding)
            except RuntimeError as err:
                if "QLinearConv tile did not complete" not in str(err):
                    raise
            else:
                raise AssertionError(f"Accepted injected fault {kind} in {tiles} tiles")
            after = board.stats()
            assert after["calls"] == before["calls"] + 1, "retry after failure"
            assert after["tiles"] == before["tiles"] + tiles
            assert np.all(output == 0xd7), "failed request published to ORT"
            # Run different data on the same session, binding and device.
            x[:] = rng.integers(89, 160, size=x.shape, dtype=np.uint8)
            session.run_with_iobinding(binding)
            np.testing.assert_array_equal(output, reference.run(None, {"x": x})[0])
            assert board.stats()["calls"] == after["calls"] + 1
    print("PASS ORT faults", len(cases) * 5, "one call, unchanged bound output, same-session recovery")


def check_concurrent(board, single):
    """Run a shared compiled QLinearConv plan and device from four callers."""
    reference, session = board.sessions(run_tiles.make_model(1, 2, 8, 240, 1, 1))
    rng = np.random.default_rng(723)
    inputs = [rng.integers(89, 160, size=(1, 1, 8, 240), dtype=np.uint8) for _ in range(64)]
    expected = [reference.run(None, {"x": x})[0] for x in inputs]
    before = board.stats()
    with ThreadPoolExecutor(max_workers=4) as pool:
        results = pool.map(lambda x: session.run(None, {"x": x})[0], inputs)
        for actual, wanted in zip(results, expected, strict=True):
            np.testing.assert_array_equal(actual, wanted)
    after = board.stats()
    assert after["calls"] - before["calls"] == len(inputs) * (16 if single else 2)
    assert after["tiles"] - before["tiles"] == len(inputs) * 16
    print("PASS shared session, four callers, 64 inputs, 245760 output values")


def mobile(board, folder):
    path = folder / "mobilenetv2-12-int8.onnx"
    image = folder / "dog.npy"
    for file, sha in ((path, MODEL_SHA), (image, SAMPLE_SHA)):
        if hashlib.sha256(file.read_bytes()).hexdigest() != sha:
            raise ValueError(f"Unexpected input {file}")
    for opts in (board.cpu, board.test):
        opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_BASIC
        opts.add_free_dimension_override_by_name("batch_size", 1)
    with tempfile.TemporaryDirectory() as profile:
        board.test.enable_profiling = True
        board.test.profile_file_prefix = str(Path(profile) / "offline")
        pair = board.sessions(str(path))
        y = board.compare("MobileNetV2", pair, {"input": np.load(image, allow_pickle=False)})
        prof = json.loads(Path(pair[1].end_profiling()).read_text())
        assigned = [e["args"]["provider"] for e in prof if e["cat"] == "Node" and e["args"].get("provider")]
        assert len(assigned) >= 65 and set(assigned) == {TEST_NAME}, assigned
        assert y.size == 1000 and np.argmax(y) == 258
        print("MobileNetV2 offline", dict(nodes=len(assigned), equal=y.size, top1=int(np.argmax(y)),
                                           sha256=hashlib.sha256(y.tobytes()).hexdigest()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("--baseline", action="store_true", help="Original r7s static matrix coverage")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--single", action="store_true", help="Disable the tile batch capability")
    mode.add_argument("--compact", action="store_true", help="Use negotiated opcode 12")
    parser.add_argument("--mobile", type=Path, help="Directory containing local model and dog.npy")
    args = parser.parse_args()
    path = args.library.resolve(strict=True)
    dll = ct.CDLL(str(path))
    dll.ResetOfflineStats.argtypes = [ct.c_int]
    dll.ResetOfflineStats.restype = None
    dll.GetOfflineStats.argtypes = [ct.POINTER(ct.c_uint64)]
    dll.GetOfflineStats.restype = None
    transport = 2 if args.compact else int(not args.single)
    dll.ResetOfflineStats(transport)
    ort.register_execution_provider_library(TEST_NAME, str(path))
    try:
        board = Offline(dll)
        print("Host CPU simulator", ort.__version__, ("single", "batched", "compact")[transport])
        x = np.arange(64, dtype=np.uint8).reshape(1,1,8,8)
        board.compare("Center tap", board.sessions(MODEL), {"x": x})
        for suite in [run_geometry, run_ops, run_matrix]:
            suite.run(board)
        check_groups(board, args.single)
        stats = board.stats()
        assert bool(stats["batches"]) != args.single
        print("PASS local cases", board.cases, "values", board.outputs, json.dumps(stats))
        if not args.baseline:
            board.test.log_severity_level = 4
            run_dynamic.run(board)
            print("PASS including dynamic matrices", board.cases, "values", board.outputs)
            check_faults(board, args.single)
            check_concurrent(board, args.single)
        if args.mobile:
            dll.ResetOfflineStats(transport)
            mobile(board, args.mobile)
            stats = board.stats()
            assert bool(stats["batches"]) != args.single
            print("Modeled MobileNetV2 transfers", json.dumps(stats))
    finally:
        ort.unregister_execution_provider_library(TEST_NAME)


if __name__ == "__main__":
    main()
