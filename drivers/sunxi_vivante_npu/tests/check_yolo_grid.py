# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the SDK V3 YOLOv5 output lattice and printed box compatibility.

Supply the original .nb and raw FP32 heads in stride order (8, 16, 32).
This checks the representation. It does not supply reference predictions.
"""
import argparse
import hashlib
from pathlib import Path
import struct

import numpy as np


MODEL = '6c6cb261f41fcc774134b90d0e1f2a17675cd6da1e8f1c6d2b61460cfd584158'
HEADS = [(8, 83, [(10, 13), (16, 30), (33, 23)]),
         (16, 75, [(30, 61), (62, 45), (59, 119)]),
         (32, 71, [(116, 90), (156, 198), (373, 326)])]
README = {'dog': (113, 249, 254, 594), 'truck': (390, 86, 575, 194),
          'bicycle': (88, 146, 462, 468)}
# All sample boxes are interior to the 640x640 frame. Allow either
# rounding at a half-integer and 0.01 px more for FP32 arithmetic.
LIMIT = 0.51


def parameters(blob, op):
    def table(index):
        return struct.unpack_from('<I', blob, 376 + index * 8)[0]

    kind, index = struct.unpack_from('<II', blob, table(3) + op * 32)
    if kind != 2:
        raise ValueError('Expected NN operation')
    q = struct.unpack_from('<48I', blob, table(6) + index * 192)
    bits = (((q[2] >> 26) & 1) | ((q[15] >> 22) & 63) << 1 |
            (q[17] >> 24) << 7 | ((q[22] >> 18) & 255) << 15 |
            ((q[2] >> 27) & 31) << 23 | ((q[15] >> 28) & 7) << 28)
    return struct.unpack('<f', struct.pack('<I', bits))[0], (q[15] >> 2) & 255


def axis_error(centers, half_size, left, right):
    # max(|dc - dh|, |dc + dh|) = |dc| + |dh|. Codes for center and
    # extent are independent. Taking the two minima therefore covers
    # all possible cell and byte pairs, even combinations never emitted.
    return (np.abs(centers - (left + right) / 2).min() +
            np.abs(half_size - (right - left) / 2).min())


def check(model, heads):
    if hashlib.sha256(model).hexdigest() != MODEL:
        raise ValueError('Operation indexes apply only to the SDK V3 YOLOv5 model')
    print('model', MODEL)
    best = {k: (float('inf'), 0, 0) for k in README}
    total = 0
    for (stride, op, anchors), raw in zip(HEADS, heads, strict=True):
        scale, zero = parameters(model, op)
        side = 640 // stride
        data = np.frombuffer(raw, dtype='<f4').astype(np.float64)
        if data.size != side * side * 3 * 85 or not np.isfinite(data).all():
            raise ValueError('Malformed head')
        codes = np.rint(data / scale) + zero
        error = np.abs(data - (codes - zero) * scale).max()
        if codes.min() < 0 or codes.max() > 255 or error > 2e-6:
            raise ValueError(f'Stride {stride} off grid, error={error}')
        print(f'stride={stride} op={op} scale={scale} zero={zero} values={data.size} '
              f'error={error:.9g} sha256={hashlib.sha256(raw).hexdigest()}')
        total += data.size
        p = 1 / (1 + np.exp(-(np.arange(256) - zero) * scale))
        centers = (2 * p - .5 + np.arange(side)[:, None]) * stride
        for a, (width, height) in enumerate(anchors):
            for label, (x0, y0, x1, y1) in README.items():
                ex = axis_error(centers, 2 * p * p * width, x0, x1)
                ey = axis_error(centers, 2 * p * p * height, y0, y1)
                best[label] = min(best[label], (max(ex, ey), stride, a))
    print(f'PASS {total} FP32 values on V3 output grids')
    for label, (error, stride, a) in best.items():
        print(f'{label} minimum worst coordinate error={error:.6f} px '
              f'stride={stride} anchor={a} within {LIMIT} px={error <= LIMIT}')
    print('Only coordinate representability was checked. SDK IoU is a separate test.')


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('model', type=Path)
    cli.add_argument('heads', type=Path, nargs=3)
    args = cli.parse_args()
    check(args.model.read_bytes(), [path.read_bytes() for path in args.heads])
