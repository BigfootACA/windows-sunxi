# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise changing MatMul and Gemm dimensions in one ORT session."""
import numpy as np
from vip_test import check, graph, init, node


def rejected(board, sessions, feed):
    before = board.stats()
    try:
        sessions[1].run(None, feed)
    except Exception as err:
        if 'Invalid matrix' not in str(err):
            raise
    else:
        raise AssertionError('Invalid matrix input accepted')
    if board.stats() != before:
        raise AssertionError('Invalid matrix submitted work')
    print('PASS rejected matrix shapes', [x.shape for x in feed.values()])


def run(board):
    rng = np.random.default_rng(20261213)
    for dtype, code in [(np.float32, 1), (np.float16, 10)]:
        def data(*shape):
            return rng.integers(-8, 9, shape).astype(dtype) / dtype(8)

        model = graph([node('MatMul', ['x', 'w'])], [],
                      [('x', code, ['B', 1, 'M', 'K']), ('w', code, [1, 'C', 'L', 'N'])],
                      [('y', code, ['B', 'C', 'M', 'N'])])
        pair = board.sessions(model)
        for batch, groups, m, k, n in [(2, 3, 4, 5, 6), (1, 1, 65, 13, 2), (3, 2, 7, 12, 3)]:
            x, w = data(batch, 1, m, k), data(1, groups, k, n)
            board.compare('dynamic broadcast MatMul', pair, {'x': x, 'w': w},
                          oracle=(x.astype(np.float64) @ w.astype(np.float64)).astype(dtype))
        rejected(board, pair, {'x': data(1, 1, 2, 4), 'w': data(1, 1, 5, 3)})
        # Small operands, but their broadcast product would exceed 64 MiB.
        rejected(board, pair, {'x': data(64, 1, 100, 1), 'w': data(1, 64, 1, 100)})
        x, w = data(1, 1, 3, 2), data(1, 2, 2, 4)
        board.compare('MatMul after rejection', pair, {'x': x, 'w': w},
                      oracle=(x.astype(np.float64) @ w.astype(np.float64)).astype(dtype))

        w = data(5, 7)
        model = graph([node('Gemm', ['x', 'w', 'bias'], transA=1, transB=1, beta=0.5)],
                      [init('w', w)], [('x', code, [7, 'M']), ('bias', code, ['R', 'S'])],
                      [('y', code, ['M', 5])])
        pair = board.sessions(model)
        rejected(board, pair, {'x': data(7, 3), 'bias': data(2, 5)})
        for m, shape in [(3, (1, 5)), (14, (14, 1)), (6, (6, 5))]:
            x, bias = data(7, m), data(*shape)
            expected = x.T.astype(np.float64) @ w.T.astype(np.float64) + 0.5*bias.astype(np.float64)
            board.compare('dynamic transposed Gemm', pair, {'x': x, 'bias': bias},
                          oracle=expected.astype(dtype))


if __name__ == '__main__':
    check(run)
