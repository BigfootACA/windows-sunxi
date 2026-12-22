# SPDX-License-Identifier: GPL-2.0-or-later
"""Two-node UINT8-quantized RGB regression for the ABI v4 Windows plugin."""
import argparse
import ctypes as ct
from pathlib import Path
import numpy as np
import onnxruntime as ort
from run_qconv import NAME, DeviceInfo, counters
from run_tiles import b, u, value, const, tile_groups


def network():
    nodes = b''
    initializers = b''
    for layer, src, dst, ci, co in [('a', 'x', 'hidden', 3, 4), ('b', 'hidden', 'y', 4, 2)]:
        args = [src] + [layer + key for key in ['xs','xz','w','ws','wz','ys','yz','bias']]
        node = b''.join(b(1, k) for k in args) + b(2, dst) + b(3, layer) + b(4, 'QLinearConv')
        node += b(5, b(1, 'pads') + u(20, 7) + u(8, 1)*4)
        nodes += b(1, node)
        for key in ('xs','ws','ys'):
            initializers += const(layer+key, 1, [], np.array(1, dtype='<f4').tobytes())
        for key in ('xz','wz','yz'):
            initializers += const(layer+key, 2, [], bytes([128]))
        weights = np.full((co, ci, 3, 3), 128, dtype=np.uint8)
        for m in range(co):
            for c in range(ci):
                weights[m, c, (m+c)%3, (m+2*c)%3] = 129 if (m+c)%2 else 127
        initializers += const(layer+'w', 2, weights.shape, weights.tobytes())
        initializers += const(layer+'bias', 6, [co], np.arange(co, dtype='<i4').tobytes())
    graph = nodes + b(2, 'VipDenseChain') + initializers
    graph += b(11, value('x', [1, 3, 47, 51])) + b(12, value('y', [1, 2, 47, 51]))
    graph += b(13, value('hidden', [1, 4, 47, 51]))
    return u(1, 9) + b(7, graph) + b(8, u(2, 13))


def verify(lib):
    model = network()
    cpu = ort.InferenceSession(model, providers=['CPUExecutionProvider'])
    devices = [d for d in ort.get_ep_devices() if d.ep_name == NAME]
    if len(devices) != 1:
        raise RuntimeError(f'Expected one VIP9000 EP device, found {len(devices)}')
    opts = ort.SessionOptions()
    opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    opts.add_session_config_entry('session.disable_cpu_ep_fallback', '1')
    opts.add_provider_for_devices(devices, {})
    session = ort.InferenceSession(model, opts)
    session.disable_fallback()
    if NAME not in session.get_providers():
        raise RuntimeError('VIP9000 provider missing')
    for seed in [42, 73]:
        data = np.random.default_rng(seed).integers(101, 156, (1, 3, 47, 51), dtype=np.uint8)
        ref = cpu.run(None, {'x': data})[0]
        before = counters(lib)
        result = session.run(None, {'x': data})[0]
        after = counters(lib)
        np.testing.assert_array_equal(result, ref)
        minimum = 2 * sum(tile_groups(depth, m, 47, 51, before.caps)[1]
                          for depth, m in [(3, 4), (4, 2)])
        if (after.luid != before.luid or after.faults != before.faults or
                after.completed < before.completed + minimum or after.submitted < before.submitted + minimum):
            raise RuntimeError('Incomplete execution or adapter fault')
        print(f'PASS two-layer 3->4->2 seed {seed}, {ref.size} exact outputs, {after.completed-before.completed} completions')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dll', type=Path, nargs='?', default=Path(__file__).with_name('sunxi_npu_ep.dll'))
    path = str(parser.parse_args().dll.resolve(strict=True))
    lib = ct.CDLL(path)
    lib.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    lib.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    lib.SunxiNpuEpClose.restype = None
    lib.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
    ort.register_execution_provider_library(NAME, path)
    try:
        verify(lib)
    finally:
        ort.unregister_execution_provider_library(NAME)
