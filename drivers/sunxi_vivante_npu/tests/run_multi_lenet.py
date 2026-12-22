# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare one multi-port V3 invocation with independent single-branch calls."""
import argparse
import ctypes as ct
import hashlib
from pathlib import Path

import numpy as np
import onnxruntime as ort

from make_multi_lenet import compose
from run_epcontext import BoundGraph
from run_nbg import execute, tensors
from run_qconv import DeviceInfo, NAME, counters
from sunxi_winml import session
from wrap_nbg import describe, wrap


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('dll', type=Path)
    cli.add_argument('original', type=Path)
    cli.add_argument('multi', type=Path)
    cli.add_argument('digits', type=Path)
    cli.add_argument('--export', type=Path, help='New directory for Windows ML inputs and references')
    args = cli.parse_args()
    model, blob = args.original.read_bytes(), args.multi.read_bytes()
    layout = describe(blob)
    count = len(layout[0])
    if compose(model, count) != blob:
        raise ValueError('Expected exact SDK LeNet composition')
    print('multi', hashlib.sha256(blob).hexdigest(), 'branches', count)
    dll = ct.CDLL(str(args.dll.resolve(strict=True)))
    dll.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    dll.SunxiNpuEpClose.restype = None
    dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
    _, dst = tensors(dll, model)
    _, targets = tensors(dll, blob)
    data, expected = [], []
    with args.digits.open('rb') as records:
        # A ten-class softmax can saturate to one-hot outputs. Move one
        # distinguishable image through all ports in a single session.
        for i in range(100):
            row = records.read(785)
            if len(row) != 785 or row[0] > 9:
                raise ValueError('Expected label and 784 grayscale bytes')
            image = row[1:]
            result, = execute(dll, model, [image], dst, 1, False)
            if not np.isfinite(np.frombuffer(result, dtype='<f2')).all():
                raise ValueError('Nonfinite LeNet output')
            if result in expected:
                continue
            data.append(image)
            expected.append(result)
            if len(expected) == 2:
                break
    if len(expected) != 2:
        raise AssertionError('Need two different single-model results')
    data = [data[0]] + [data[1]]*(count-1)
    expected = [expected[0]] + [expected[1]]*(count-1)
    print('single-model reference set', hashlib.sha256(b''.join(expected)).hexdigest())
    start = counters(dll)
    result = execute(dll, blob, data, targets, 3, False, True)
    if tuple(result) != tuple(expected):
        raise AssertionError('Native output differs from original model')
    print(f'PASS native {count} independent ports, three runs')
    ort.register_execution_provider_library(NAME, str(args.dll.resolve()))
    wrapped = wrap(blob)
    bound = BoundGraph(session(wrapped), layout, data)
    epochs = 16
    for shift in range(epochs):
        wanted = []
        for k, slot in enumerate(bound.inputs):
            idx = (shift+k) % count
            slot[:] = np.frombuffer(data[idx], dtype=np.uint8)
            wanted.append(expected[idx])
        if tuple(bound.run()) != tuple(wanted):
            raise AssertionError(f'Port mismatch at rotation {shift}')
    end = counters(dll)
    if (end.luid != start.luid or end.faults != start.faults or
            end.completed-start.completed < 2*(epochs+3) or
            end.submitted-start.submitted != end.completed-start.completed):
        raise RuntimeError('Hardware counters disagree')
    print(f'PASS {epochs} rotations in one ORT EPContext session, {count*epochs} port comparisons, '
          f'{end.completed-start.completed} completions including native, 0 new faults')
    if args.export:
        args.export.mkdir()
        (args.export/'context.onnx').write_bytes(wrapped)
        for index, (image, result) in enumerate(zip(data, expected, strict=True)):
            (args.export/f'x{index}.bin').write_bytes(image)
            (args.export/f'y{index}.bin').write_bytes(result)


if __name__ == '__main__':
    main()
