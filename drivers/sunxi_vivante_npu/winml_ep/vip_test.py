# SPDX-License-Identifier: GPL-2.0-or-later
"""ONNX wire helpers and board-only VIP9000 hardware checks."""
import argparse
import ctypes as ct
from pathlib import Path

import numpy as np
import onnxruntime as ort

from run_qconv import NAME, DeviceInfo, counters
from run_tiles import b, u, const


def tensor(name, dtype, shape):
    dims = b''.join(b(1, b(2, d) if isinstance(d, str) else u(1, d)) for d in shape)
    return b(1, name) + b(2, b(1, u(1, dtype) + b(2, dims)))


def node(kind, inputs, output='y', domain='', **attrs):
    op = b''.join(b(1, x) for x in inputs) + b(2, output) + b(3, output) + b(4, kind)
    if domain:
        op += b(7, domain)
    for key, v in attrs.items():
        if isinstance(v, str):
            data = u(20, 3) + b(4, v)
        elif isinstance(v, int):
            data = u(20, 2) + u(3, v)
        elif isinstance(v, float):
            data = u(20, 1) + bytes([21]) + np.array(v, dtype='<f4').tobytes()
        else:
            data = u(20, 7) + b''.join(u(8, n) for n in v)
        op += b(5, b(1, key) + data)
    return b(1, op)


def init(name, x):
    x = np.asarray(x)
    kind = {np.float32: 1, np.uint8: 2, np.int8: 3, np.int32: 6,
            np.int64: 7, np.float16: 10}[x.dtype.type]
    return const(name, kind, x.shape, x.tobytes())


def graph(nodes, constants, inputs, outputs, opset=13, ms=False):
    g = b''.join(nodes) + b(2, 'VIP9000') + b''.join(constants)
    g += b''.join(b(11, tensor(*t)) for t in inputs)
    g += b''.join(b(12, tensor(*t)) for t in outputs)
    model = u(1, 9) + b(7, g) + b(8, u(2, opset))
    if ms:
        model += b(8, b(1, 'com.microsoft') + u(2, 1))
    return model


class Board:
    def __init__(self, dll):
        self.dll = dll
        devices = [d for d in ort.get_ep_devices() if d.ep_name == NAME]
        if len(devices) != 1:
            raise RuntimeError(f'Expected one VIP9000 EP, found {len(devices)}')
        self.npu, self.cpu = ort.SessionOptions(), ort.SessionOptions()
        for opts in [self.npu, self.cpu]:
            opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
            opts.intra_op_num_threads = 1
        self.npu.add_session_config_entry('session.disable_cpu_ep_fallback', '1')
        self.npu.add_provider_for_devices(devices, {})
        self.outputs = self.cases = 0

    def stats(self):
        info = counters(self.dll)
        return info.luid, info.submitted, info.completed, info.faults

    def sessions(self, model):
        ref = ort.InferenceSession(model, self.cpu, providers=['CPUExecutionProvider'])
        test = ort.InferenceSession(model, self.npu)
        test.disable_fallback()
        if NAME not in test.get_providers():
            raise RuntimeError('VIP9000 EP absent')
        return ref, test

    def compare(self, title, sessions, feed, minimum=2, atol=0, oracle=None):
        ref, test = sessions
        cpu = ref.run(None, feed)[0]
        expected = cpu if oracle is None else oracle
        if oracle is not None and not np.array_equal(cpu, oracle):
            print(f'{title} ORT {ort.__version__} CPU vs independent reference: '
                  f'{np.count_nonzero(cpu != oracle)} values differ, '
                  f'maxerr={np.max(np.abs(cpu.astype(np.float64)-oracle.astype(np.float64))):g}')
        before = counters(self.dll)
        actual = test.run(None, feed)[0]
        after = counters(self.dll)
        delta = after.completed - before.completed
        if (after.luid != before.luid or after.faults != before.faults or
                delta < minimum or after.submitted - before.submitted < minimum):
            raise RuntimeError(f'{title} incomplete or faulted submission')
        if actual.dtype != expected.dtype or actual.shape != expected.shape:
            raise AssertionError((title, actual.dtype, actual.shape, expected.dtype, expected.shape))
        if atol:
            np.testing.assert_allclose(actual, expected, atol=atol, rtol=0, err_msg=title)
        else:
            np.testing.assert_array_equal(actual, expected, err_msg=title)
        error = np.max(np.abs(actual.astype(np.float64) - expected.astype(np.float64)))
        print(f'PASS {title} {actual.shape} values={actual.size} maxerr={error:g} completions={delta}')
        self.outputs += actual.size
        self.cases += 1
        return actual


def check(main):
    parser = argparse.ArgumentParser()
    parser.add_argument('dll', type=Path, nargs='?', help='Explicit test DLL or default active DriverStore package')
    requested = parser.parse_args().dll
    if requested:
        path = str(requested.resolve(strict=True))
    else:
        from sunxi_winml import installed_library
        path = str(installed_library())
    dll = ct.CDLL(path)
    dll.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    dll.SunxiNpuEpClose.restype = None
    dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
    from sunxi_winml import registered_device
    owned = registered_device() is None
    if requested and not owned:
        raise RuntimeError('Use an empty runtime for an explicit EP test')
    if owned:
        ort.register_execution_provider_library(NAME, path)
    try:
        board = Board(dll)
        main(board)
        end = counters(dll)
        print(f'PASS {board.cases} runs, {board.outputs} values, LUID={end.luid:016x} '
              f'faults={end.faults}, CPU fallback disabled')
    finally:
        if owned:
            ort.unregister_execution_provider_library(NAME)
