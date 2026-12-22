# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare VIP9000 tiles against an independent ORT CPU session on the target."""
import argparse
import ctypes as ct
import math
from pathlib import Path

import numpy as np
import onnxruntime as ort

from run_qconv import NAME, DeviceInfo, counters

# Minimal ONNX IR 9 writer. No dependency on an ARM64 onnx wheel.
def varint(x):
    if x < 0:  # Negative protobuf int64 attributes use ten bytes.
        x &= (1 << 64) - 1
    return bytes([x]) if x < 128 else bytes([128|(x&127)]) + varint(x>>7)
def u(k,v):
    return varint(k*8)+varint(v)
def b(k,v):
    if type(v)==str: v=v.encode()
    return varint(k*8+2)+varint(len(v))+v
def value(name,shape):
    dims=b''.join(b(1,u(1,d)) for d in shape)
    return b(1,name)+b(2,b(1,u(1,2)+b(2,dims)))
def const(name,kind,dims,data):
    return b(5,b''.join(u(1,d) for d in dims)+u(2,kind)+b(8,name)+b(9,data))

def make_model(c, m, h, w, pad, groups):
    names = ['x', 'xs', 'xz', 'w', 'ws', 'wz', 'ys', 'yz', 'bias']
    node = b''.join(b(1, i) for i in names) + b(2, 'y') + b(3, 'conv') + b(4, 'QLinearConv')
    for name, seq in [('strides', [1, 1]), ('pads', [pad]*4), ('kernel_shape', [3, 3])]:
        node += b(5, b(1, name) + u(20, 7) + b''.join(u(8, i) for i in seq))
    node += b(5, b(1, 'group') + u(20, 2) + u(3, groups))
    g = b(1, node) + b(2, 'VipTiles')
    for name in ('xs', 'ys'):
        g += const(name, 1, [], np.array(1, dtype='<f4').tobytes())
    for name, zero in [('xz', 123), ('yz', 117)]:
        g += const(name, 2, [], bytes([zero]))
    scales = np.array([1 if i % 2 == 0 else 0.5 for i in range(m)], dtype='<f4')
    g += const('ws', 1, [m], scales.tobytes())
    g += const('wz', 2, [m], bytes([128]*m))
    shape = [m, c // groups, 3, 3]
    weights = np.full(shape, 128, dtype=np.uint8)
    for i in range(m):
        for j in range(c // groups):
            weights[i, j, (i+j) % 3, (i // 2) % 3] = 130
            weights[i, j, (i+j+1) % 3, 2] = 126
    if c == 3 and groups == 1:
        weights[0] = 128
        weights[0, :, 1, 1] = [130, 126, 129]
    g += const('w', 2, shape, weights.tobytes())
    g += const('bias', 6, [m], (np.arange(m, dtype='<i4') * 2).tobytes())
    g += b(11, value('x', [1, c, h, w]))
    g += b(12, value('y', [1, m, h + 2*pad - 2, w + 2*pad - 2]))
    return u(1, 9) + b(7, g) + b(8, u(2, 13))


CASES = [(1, 3, 33, 65, 0, 1), (3, 6, 61, 34, 1, 3), (3, 3, 224, 224, 1, 3),
             (3, 4, 224, 224, 1, 1), (6, 8, 49, 52, 0, 2), (16, 2, 23, 20, 1, 1),
             (17, 2, 12, 10, 1, 1), (32, 2, 13, 11, 1, 1), (64, 2, 7, 8, 1, 1),
             (96, 2, 5, 6, 0, 1), (128, 2, 5, 5, 0, 1), (160, 2, 4, 4, 0, 1)]


def tile_groups(depth, channels, rows, cols, caps, groups=1):
    """Number of tiles and minimum FE groups for valid stride-one 3x3."""
    side = min(32, math.isqrt(2048 // depth)) - 2
    per_filter = math.ceil(rows / side) * math.ceil(cols / side)
    slots = 1
    if caps & (1 << 9):  # SUNXI_NPU_CAP_TILE_BATCH
        rect_h = min(side, rows)
        if depth == 1 and rect_h <= 4:
            rect_h = 6
        slots = 8 if min(side, cols) * rect_h <= 512 else 4
    m = channels // groups
    independent = m == 1 and groups > 1 and bool(caps & (1 << 18))
    if not caps & (1 << 17) or (m == 1 and not independent):
        return channels * per_filter, channels * math.ceil(per_filter / slots)
    packets = 0
    filters = channels if independent else m
    size = (min(side,cols)+2)*(min(side,rows)+2)*depth
    for start in range(0,filters,8):
        n = min(8,filters-start)
        # The driver receives one weight vector per filter. In independent
        # mode each tile contributes n inputs to the 64 KiB packet.
        limit = min(8,(65536-128-9*n*depth)//(size*n)) if independent else 8
        packets += math.ceil(per_filter / (limit if n > 1 else slots))
    return channels*per_filter, packets * (1 if independent else groups)


def check(dll):
    devices = [d for d in ort.get_ep_devices() if d.ep_name == NAME]
    if len(devices) != 1:
        raise RuntimeError(f'Expected one VIP9000 EP device, found {len(devices)}')
    cpu = ort.SessionOptions()
    cpu.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    cpu.intra_op_num_threads = 1
    opts = ort.SessionOptions()
    opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    opts.intra_op_num_threads = 1
    opts.add_session_config_entry('session.disable_cpu_ep_fallback', '1')
    opts.add_provider_for_devices(devices, {})
    rng = np.random.default_rng(9000)
    for c, m, h, w, pad, groups in CASES:
        model = make_model(c, m, h, w, pad, groups)
        x = rng.integers(89, 160, size=(1, c, h, w), dtype=np.uint8)
        if c == 3 and groups == 1:
            # +200 and -196 must cancel before the first filter is requantized.
            x[0, 0, 0, 0], x[0, 1, 0, 0], x[0, 2, 0, 0] = 223, 221, 123
        reference = ort.InferenceSession(model, cpu, providers=['CPUExecutionProvider'])
        expected = reference.run(None, {'x': x})[0]
        session = ort.InferenceSession(model, opts)
        session.disable_fallback()
        if NAME not in session.get_providers():
            raise RuntimeError('VIP9000 provider missing')
        before = counters(dll)
        actual = session.run(None, {'x': x})[0]
        after = counters(dll)
        np.testing.assert_array_equal(actual, expected)
        if c == 3 and groups == 1 and int(actual[0, 0, 0, 0]) != 121:
            raise AssertionError('channel cancellation failed')
        tiles, submissions = tile_groups(c // groups, m, *actual.shape[2:], before.caps, groups)
        if (after.luid != before.luid or after.faults != before.faults
                or after.completed < before.completed + 2*submissions
                or after.submitted < before.submitted + 2*submissions):
            raise RuntimeError('Incomplete or faulted tile submissions')
        print(f'PASS {c}->{m} {h}x{w} pad={pad} groups={groups}, {tiles} tiles, '
              f'{submissions} groups, {actual.size} exact outputs')
    # One more plane than the wide command permits must be declined.
    dense = make_model(161, 3, 8, 8, 0, 1)
    opts.log_severity_level = 4
    ort.InferenceSession(dense, cpu, providers=['CPUExecutionProvider'])
    try:
        ort.InferenceSession(dense, opts)
    except Exception as err:
        if 'fallback' not in str(err).lower():
            raise
        print('PASS over-limit depth rejected with CPU EP fallback disabled')
    else:
        raise RuntimeError('Unexpected over-limit depth acceptance')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dll', type=Path, nargs='?',
                        default=Path(__file__).with_name('sunxi_npu_ep.dll'))
    path = str(parser.parse_args().dll.resolve(strict=True))
    lib = ct.CDLL(path)
    lib.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    lib.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    lib.SunxiNpuEpClose.restype = None
    lib.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
    ort.register_execution_provider_library(NAME, path)
    try:
        check(lib)
    finally:
        ort.unregister_execution_provider_library(NAME)
