# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare activation, pooling, binary, matrix and residual graphs on VIP9000."""
import numpy as np
from vip_test import check, graph, init, node


def run(board):
    rng = np.random.default_rng(735)
    shape = [2, 3, 17, 19]
    ms = 'com.microsoft'
    fp, u8 = np.float32, np.uint8
    x = rng.integers(0, 256, shape, dtype=u8)
    x.flat[:256] = np.arange(256, dtype=u8)
    for dtype, code, lo, hi in [(u8, 2, 17, 91), (np.int8, 3, 0, 6), (np.int8, 3, -93, 105)]:
        model = graph([node('Clip', ['x', 'a', 'b'])], [init('a', dtype(lo)), init('b', dtype(hi))],
                      [('x', code, shape)], [('y', code, shape)])
        board.compare(f'Clip {lo}..{hi}', board.sessions(model), {'x': x.view(dtype)})
    model = graph([node('Relu', ['x'])], [], [('x', 3, shape)], [('y', 3, shape)], opset=14)
    board.compare('Relu', board.sessions(model), {'x': x.view(np.int8)})

    for signed in [False, True]:
        code, dtype = (3, np.int8) if signed else (2, u8)
        model = graph([node('MaxPool', ['x'], kernel_shape=[3, 2], strides=[2, 1], pads=[1, 0, 0, 1])],
                      [], [('x', code, shape)], [('y', code, [2, 3, 8, 19])])
        board.compare('MaxPool', board.sessions(model), {'x': x.view(dtype)})
    for mode in [0, 1, 2]:
        op = 'QLinearAveragePool' if mode != 2 else 'QLinearGlobalAveragePool'
        size = shape if mode != 2 else [2, 5, 7, 7]
        out = [2, 3, 9, 10] if mode != 2 else [2, 5, 1, 1]
        attrs = dict(kernel_shape=[3, 3], strides=[2, 2], pads=[1]*4, count_include_pad=mode) if mode != 2 else {}
        q = [init('s', fp(1)), init('z', u8(127)), init('os', fp(1)), init('oz', u8(125))]
        model = graph([node(op, ['x', 's', 'z', 'os', 'oz'], domain=ms, **attrs)], q,
                      [('x', 2, size)], [('y', 2, out)], ms=True)
        board.compare(f'{op} {mode}', board.sessions(model), {'x': rng.integers(0, 256, size, dtype=u8)})

    for op in ['QLinearAdd', 'QLinearMul']:
        for k, rhs in enumerate([shape, [1, 3, 1, 1], [1]]):
            scale = 1 if op == 'QLinearAdd' else 32
            q = [init('as', fp(1)), init('az', u8(123)), init('bs', fp(2)),
                 init('bz', u8([0, 123, 192][k])), init('os', fp(scale)), init('oz', u8(91))]
            inputs = [('x', 2, shape)]
            feeds = {'x': x}
            b = rng.integers(0, 256, rhs, dtype=u8)
            if k == 2:
                q.append(init('b', b))
            else:
                inputs.append(('b', 2, rhs))
                feeds.update(b=b)
            model = graph([node(op, ['x', 'as', 'az', 'b', 'bs', 'bz', 'os', 'oz'], domain=ms)],
                          q, inputs, [('y', 2, shape)], ms=True)
            board.compare(f'{op} {rhs}', board.sessions(model), feeds)

    for depth in [3, 64, 144, 1280]:
        weights = rng.integers(126, 131, (depth, 7), dtype=u8)
        q = [init('as', fp(1)), init('az', u8(123)), init('bs', fp(1)), init('b', weights),
             init('bz', u8(128)), init('os', fp(1)), init('oz', u8(91))]
        model = graph([node('QLinearMatMul', ['x','as','az','b','bs','bz','os','oz'])],
                      q, [('x', 2, [13, depth])], [('y', 2, [13, 7])])
        board.compare(f'QLinearMatMul k={depth}', board.sessions(model),
                      {'x': rng.integers(115, 135, (13, depth), dtype=u8)})

    for combine in [False, True]:
        q = [init('xs', fp(.0625)), init('xz', u8(128)), init('ss', fp(1/256)), init('sz', u8(0))]
        inputs = ['x','xs','xz','ss','sz']
        ops = [node('QLinearSigmoid', inputs, 'gate' if combine else 'y', ms)]
        if combine:
            ops.append(node('QLinearMul', ['x','xs','xz','gate','ss','sz','xs','xz'], 'y', ms))
        model = graph(ops, q, [('x', 2, [256])], [('y', 2, [256])], ms=True)
        board.compare('SiLU' if combine else 'Sigmoid', board.sessions(model),
                      {'x': np.arange(256, dtype=u8)}, minimum=4 if combine else 2)


if __name__ == '__main__':
    check(run)
