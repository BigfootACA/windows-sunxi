# SPDX-License-Identifier: GPL-2.0-or-later
"""Board regressions for logical convolution layouts and quantized data types."""
import numpy as np
from vip_test import check, graph, init, node
from run_qconv import counters


def run(board):
    rng = np.random.default_rng(733)
    caps = counters(board.dll).caps
    bank = bool(caps & (1 << 17))
    # inputs, outputs, groups, kernel, strides, dilations, pads, signed, actual N/H/W
    cases = [
        (3, 4, 1, 1, [1, 1], [1, 1], [0]*4, False, [(1, 1, 1), (2, 23, 39), (1, 257, 7)]),
        (6, 8, 2, 1, [2, 2], [1, 1], [0]*4, False, [(2, 39, 32)]),
        (8, 8, 8, 1, [1, 2], [1, 1], [0]*4, True, [(1, 2, 37)]),
        (17, 3, 1, 1, [1, 1], [1, 1], [0]*4, False, [(1, 21, 23)]),
        (64, 4, 1, 1, [2, 1], [1, 1], [0]*4, True, [(1, 21, 17)]),
        (144, 2, 1, 1, [1, 1], [1, 1], [0]*4, False, [(1, 5, 7)]),
        (192, 4, 1, 1, [1, 1], [1, 1], [0]*4, True, [(1, 5, 7)]),
        (384, 4, 1, 1, [1, 1], [1, 1], [0]*4, False, [(1, 3, 3)]),
        (960, 3, 1, 1, [1, 1], [1, 1], [0]*4, False, [(1, 7, 7)]),
        (1440, 2, 1, 1, [1, 1], [1, 1], [0]*4, True, [(1, 2, 3)]),
        (3, 4, 1, 3, [2, 2], [1, 1], [1, 0, 0, 1], False, [(1, 63, 62), (2, 34, 27)]),
        (3, 3, 3, 3, [2, 2], [1, 1], 'SAME_UPPER', False, [(1, 224, 224), (1, 35, 33)]),
        (3, 3, 3, 3, [2, 2], [1, 1], 'SAME_LOWER', True, [(1, 32, 40)]),
        (6, 4, 2, 3, [1, 2], [2, 3], [2, 1, 2, 2], True, [(1, 31, 21)]),
        (16, 2, 1, 3, [2, 2], [2, 2], [1, 1, 2, 0], False, [(1, 23, 27)]),
    ]
    for ci, co, groups, k, stride, dilation, pad, signed, shapes in cases:
        dtype, code = (np.int8, 3) if signed else (np.uint8, 2)
        wz = 0 if signed else 128
        xz, yz = wz - 5, wz + 7
        attrs = dict(strides=stride, dilations=dilation, group=groups)
        if isinstance(pad, str):
            attrs['auto_pad'] = pad
        else:
            attrs['pads'] = pad
        weights = (2*rng.integers(-2, 3, (co, ci//groups, k, k)) + wz).astype(dtype)
        # Nonzero weights at both ends, also exercising signed saturation.
        weights[0].flat[0] = wz + 4
        weights[0].flat[-1] = wz - 2
        constants = [
            init('xs', np.float32(1)), init('xz', dtype(xz)), init('w', weights),
            init('ws', np.array([1 if i % 2 == 0 else .5 for i in range(co)], np.float32)),
            init('wz', np.full(co, wz, dtype=dtype)), init('ys', np.float32(1)),
            init('yz', dtype(yz)), init('b', 2*np.arange(co, dtype=np.int32))]
        inputs = ['x', 'xs', 'xz', 'w', 'ws', 'wz', 'ys', 'yz', 'b']
        model = graph([node('QLinearConv', inputs, **attrs)], constants,
                      [('x', code, ['N', ci, 'H', 'W'])], [('y', code, ['N', co, 'Y', 'X'])])
        name = f'k{k} {ci}->{co} g{groups} s{stride} d{dilation} p{pad} {dtype.__name__}'
        sessions = board.sessions(model)
        for n, h, w in shapes:
            x = rng.integers(xz-55, xz+56, (n, ci, h, w), dtype=dtype)
            x.flat[0], x.flat[-1] = np.iinfo(dtype).min, np.iinfo(dtype).max
            # At least one pair of hardware completions per bank, image
            # and group. An unbanked kernel still requires one per filter.
            packets = groups*((co//groups + 7)//8) if bank else co
            if co == groups and caps & (1 << 18):
                packets = (co+7)//8
            board.compare(name, sessions, {'x': x}, minimum=2*n*packets)


if __name__ == '__main__':
    check(run)
