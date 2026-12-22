# SPDX-License-Identifier: GPL-2.0-or-later
"""VIP9000 matrix product checks, including FP16 batches and GEMM bias."""
import time
import numpy as np
from vip_test import check, graph, init, node


def run(board):
    rng = np.random.default_rng(720)
    start = time.perf_counter()
    for dtype, code in [(np.float32, 1), (np.float16, 10)]:
        for ta, tb in [(0, 0), (1, 0), (0, 1), (1, 1)]:
            m, k, n = 7, 13, 4
            a = rng.integers(-45, 45, (k, m) if ta else (m, k)).astype(dtype)/dtype(16)
            b = rng.integers(-41, 41, (n, k) if tb else (k, n)).astype(dtype)/dtype(32)
            bias = rng.integers(-36, 37, (1, n) if ta else (m, 1)).astype(dtype)/dtype(8)
            model = graph([node('Gemm', ['x', 'w', 'c'], transA=ta, transB=tb, alpha=0.5, beta=-1.)],
                          [init('w', b), init('c', bias)], [('x', code, a.shape)], [('y', code, [m, n])])
            # Compare after a single final cast. ORT CPU kernels differ
            # across releases in the placement of the FP16 rounding step.
            da = (a.T if ta else a).astype(np.float64)
            db = (b.T if tb else b).astype(np.float64)
            exact = (0.5 * (da @ db) - bias.astype(np.float64)).astype(dtype)
            board.compare(f'Gemm {dtype.__name__} transA={ta} transB={tb}',
                          board.sessions(model), {'x': a}, oracle=exact)
        for shape in [(2, 5, 7), (2, 1, 5, 7)]:
            bs = (7, 3) if len(shape) == 3 else (1, 2, 7, 3)
            out = (2, 5, 3) if len(shape) == 3 else (2, 2, 5, 3)
            a = rng.integers(-20, 21, shape).astype(dtype)/dtype(16)
            b = rng.integers(-50, 51, bs).astype(dtype)/dtype(4)
            model = graph([node('MatMul', ['x','w'])], [], [('x', code, shape), ('w', code, bs)],
                          [('y', code, out)])
            board.compare(f'MatMul {dtype.__name__} broadcast', board.sessions(model),
                          {'x': a, 'w': b},
                          oracle=(a.astype(np.float64) @ b.astype(np.float64)).astype(dtype))
        a = rng.normal(size=(6, 13)).astype(dtype)
        b = rng.normal(size=(13, 3)).astype(dtype)
        model = graph([node('MatMul', ['x','w'])], [init('w', b)], [('x', code, a.shape)],
                      [('y', code, [6, 3])])
        board.compare(f'MatMul {dtype.__name__} normal', board.sessions(model),
                      {'x': a}, oracle=(a.astype(np.float64) @ b.astype(np.float64)).astype(dtype))
    for xtype, z, qtype in [(np.float16, -3, np.int8), (np.float16, 117, np.uint8)]:
        shape = [2, 4, 7, 9]
        vals = np.linspace(-20, 20, np.prod(shape), dtype=xtype).reshape(shape)
        ops = [node('QuantizeLinear', ['x', 's', 'z'], 'q'),
               node('Clip', ['q','min','max'], 'clipped'),
               node('DequantizeLinear', ['clipped', 's', 'z'])]
        constants = [init('s', xtype(.125)), init('z', qtype(z)),
                     init('min', qtype(z)), init('max', qtype(z+48))]
        model = graph(ops, constants, [('x',10,shape)], [('y',10,shape)], opset=19)
        # Opset 19 specifies nearest-even rounding of x / scale.
        quant = np.rint(vals.astype(np.float32) / .125) + z
        exact = ((np.clip(quant, z, z + 48) - z) * .125).astype(xtype)
        board.compare('FP16 Q/DQ ReLU6 '+qtype.__name__, board.sessions(model),
                      {'x': vals}, oracle=exact)
    print('matrix test seconds', round(time.perf_counter()-start, 4))


if __name__ == '__main__':
    check(run)
